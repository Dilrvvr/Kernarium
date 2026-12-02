// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The media sessions in the text of `dumpsys media_session`, which is how the
/// host reads Android's media on an image without the media bridge tool,
/// after a line that says what time it is for Android: `/proc/uptime`'s two
/// numbers, or `nowELAPSED=<milliseconds>` of `dumpsys alarm`.
///
/// The text is the guest's, and a rooted guest or an app chooses much of it
/// (a title can contain line breaks, so it can forge lines of the dump), so
/// the parser trusts none of it:
///
/// - It never traps: every number is parsed with an overflow-checked
///   conversion, every index is within a line it has cut, and a line it
///   cannot read is skipped.
/// - Each field is read from the first line that carries it, and the title is
///   the last line of a session, so a forged line cannot overwrite a field
///   that came before it. A forged session start can add a session, as any
///   app in the guest can by making a session of its own.
/// - Its bounds, which also hold the work to a fixed size:
///   `byteLimit` on the text it reads, `lineLimit` on the lines, `lineByteLimit`
///   on each line, `sessionLimit` on the sessions it keeps, and
///   `MediaSession.textLimit` on each string it keeps. What lies past a bound
///   is dropped and `wasCut` says so.
///
/// What a session offers is a `MediaSession` with source `.dump`: the dump has
/// no duration, no artwork and nothing that seeks.
///
/// This is a conservative fallback reading, not the source of the host's
/// policy or of where a command goes: that is the structured reader of the
/// media bridge. So the parser prefers to say nothing: `chosen` is nil unless
/// the dump is complete (nothing was cut, every session the dump counts was
/// read with its audio attributes, and the media button session it names is
/// among them).
public struct MediaSessionDump: Equatable, Sendable {
    public static let byteLimit = 256 * 1024
    public static let lineLimit = 8192
    public static let lineByteLimit = 4096
    public static let sessionLimit = 32
    /// How many lines at the start may hold the time.
    static let clockLines = 8

    public struct Entry: Equatable, Sendable {
        public var session: MediaSession
        /// The session's own name in the dump: its tag, its package, its tag
        /// again and its user.
        public var identity: String
        public var userId: Int
        /// Whether the session is active: an inactive session is not a
        /// candidate.
        public var active: Bool
        /// Whether this is the session the dump names as the media button
        /// session, the one a headset button reaches.
        public var isMediaButton: Bool
    }

    /// Android's elapsed real time in milliseconds when the dump was taken,
    /// nil when no line says. `nowELAPSED=` is the clock `PlaybackState`'s
    /// `updated` is read from; `/proc/uptime` is the same clock until the
    /// guest suspends, so the alarm line wins where both are there.
    public var elapsedMs: Int64?
    public var entries: [Entry]
    /// Something past a bound was dropped.
    public var wasCut: Bool
    /// The number of sessions the dump says its stacks hold, nil when no stack
    /// line says.
    public var declaredSessions: Int?
    /// The number of session blocks the parser met, whether or not it kept
    /// them.
    public var sessionBlocks: Int
    /// The dump names a media button session that is not among its sessions.
    public var buttonSessionMissing: Bool

    /// Whether the dump can be relied on to say which session is chosen:
    /// nothing was cut, the sessions it counts are the ones read, and the
    /// media button session it names is there.
    public var isComplete: Bool {
        !wasCut && !buttonSessionMissing && declaredSessions == sessionBlocks
    }

    /// The session the host follows, from a complete dump only: the media
    /// button session when there is one that is active, else the active
    /// session that is playing and was updated last (the first of them in the
    /// dump, which lists the most recently used first, when several tie), else
    /// none.
    public var chosen: Entry? {
        guard isComplete else { return nil }
        if let button = entries.first(where: { $0.isMediaButton && $0.active }) { return button }
        var best: Entry?
        for entry in entries where entry.active && entry.session.isPlaying {
            if best == nil || entry.session.updatedMs > best!.session.updatedMs { best = entry }
        }
        return best
    }

    public static func parse(_ text: String) -> MediaSessionDump {
        var wasCut = text.utf8.count > byteLimit
        let lines = splitLines(Array(text.utf8.prefix(byteLimit)), cut: &wasCut)

        var uptimeMs: Int64?
        var alarmMs: Int64?
        var buttonIdentity: String?
        var declared: Int?
        var blocks = 0
        // The sessions' stack has begun: the button line is only read before.
        var stackBegun = false
        var entries: [Entry] = []
        var current: Builder?
        var previous = ""

        func finish() {
            guard let builder = current else { return }
            current = nil
            // A session whose block ends before its audio attributes or its volume
            // type was cut.
            if builder.package != nil, !(builder.hasUsage && builder.hasVolume) { wasCut = true }
            guard let entry = builder.entry() else { return }
            if entries.count < sessionLimit {
                entries.append(entry)
            } else {
                wasCut = true
            }
        }

        for (index, line) in lines.enumerated() {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            let indent = line.prefix(while: { $0 == " " }).count
            if trimmed.hasPrefix("ownerPid=") {
                finish()
                stackBegun = true
                blocks += 1
                var builder = Builder(identity: previous, indent: indent)
                builder.userId = int(after: "userId=", in: trimmed).flatMap { Int(exactly: $0) } ?? 0
                current = builder
            } else if current != nil, trimmed.isEmpty || indent >= current!.indent {
                if !trimmed.isEmpty { current!.read(trimmed) }
            } else {
                finish()
                if trimmed.hasPrefix("Media button session is "), !stackBegun, buttonIdentity == nil {
                    let name = String(trimmed.dropFirst("Media button session is ".count))
                    buttonIdentity = name == "null" || name.isEmpty ? nil : name
                } else if trimmed.hasPrefix("Sessions Stack - have "), let count = int(after: "have ", in: trimmed),
                          count >= 0, count <= Int64(sessionLimit) * 4 {
                    stackBegun = true
                    declared = (declared ?? 0) + Int(count)
                } else if index < clockLines {
                    if uptimeMs == nil, let value = uptime(trimmed) { uptimeMs = value }
                    if alarmMs == nil, trimmed.hasPrefix("nowELAPSED="), let value = int(after: "nowELAPSED=", in: trimmed),
                       value >= 0 {
                        alarmMs = value
                    }
                }
            }
            previous = trimmed
        }
        finish()

        var buttonMissing = false
        if let buttonIdentity {
            // The name ends the session's identity, after a space.
            let match = entries.firstIndex {
                $0.identity == buttonIdentity || $0.identity.hasSuffix(" " + buttonIdentity)
            }
            if let match {
                entries[match].isMediaButton = true
            } else {
                buttonMissing = true
            }
        }
        return MediaSessionDump(
            elapsedMs: alarmMs ?? uptimeMs, entries: entries, wasCut: wasCut, declaredSessions: declared,
            sessionBlocks: blocks, buttonSessionMissing: buttonMissing)
    }

    // MARK: Reading

    /// The lines of `bytes`, at most `lineLimit` of them and each cut to
    /// `lineByteLimit` bytes, as text. A carriage return before a line feed
    /// is not part of the line.
    private static func splitLines(_ bytes: [UInt8], cut: inout Bool) -> [String] {
        var lines: [String] = []
        var start = 0
        while start <= bytes.count {
            if lines.count >= lineLimit {
                cut = true
                break
            }
            var end = start
            while end < bytes.count, bytes[end] != 0x0A { end += 1 }
            var stop = end
            if stop > start, bytes[stop - 1] == 0x0D { stop -= 1 }
            if stop - start > lineByteLimit {
                stop = start + lineByteLimit
                cut = true
            }
            lines.append(String(decoding: bytes[start..<stop], as: UTF8.self))
            start = end + 1
        }
        return lines
    }

    /// The time of a `/proc/uptime` line: two decimal numbers of seconds.
    private static func uptime(_ line: String) -> Int64? {
        let fields = line.split(separator: " ")
        guard fields.count == 2, fields.allSatisfy({ $0.allSatisfy { $0.isASCII && ($0.isNumber || $0 == ".") } }),
              let seconds = Double(fields[0]), seconds.isFinite, seconds >= 0, seconds < 1e12
        else { return nil }
        return Int64(seconds * 1000)
    }

    /// The integer that follows the first `key` in `line`, nil when the key
    /// is missing or the number is not one an `Int64` holds.
    fileprivate static func int(after key: String, in line: String) -> Int64? {
        guard let found = line.range(of: key) else { return nil }
        let rest = line[found.upperBound...]
        var digits = ""
        for character in rest.prefix(21) {
            if character == "-", digits.isEmpty {
                digits.append(character)
            } else if character.isASCII, character.isNumber {
                digits.append(character)
            } else {
                break
            }
        }
        return Int64(digits)
    }

    /// The state's code: `state=3`, or `state=PLAYING(3)` as Android 17 writes
    /// it, where the number in parentheses is the code.
    fileprivate static func stateCode(in line: String) -> Int64? {
        guard let found = line.range(of: "{state=") else { return nil }
        let rest = line[found.upperBound...]
        if let first = rest.first, first == "-" || (first.isASCII && first.isNumber) {
            return int(after: "{state=", in: line)
        }
        guard let open = rest.prefix(64).firstIndex(of: "(") else { return nil }
        let digits = rest[rest.index(after: open)...].prefix(while: { $0.isASCII && $0.isNumber })
        return digits.count <= 10 ? Int64(digits) : nil
    }

    /// The playback type of a `volumeType=` line: `LOCAL` or `REMOTE` as
    /// Android 17 writes it, or the number. A name the host does not know is
    /// no type, which is not local.
    fileprivate static func playbackType(in line: String) -> Int {
        guard let found = line.range(of: "volumeType=") else { return MediaSession.localPlayback }
        let token = line[found.upperBound...].prefix(while: { $0 != "," && !$0.isWhitespace })
        switch token {
        case "LOCAL": return MediaSession.localPlayback
        case "REMOTE": return 2
        default:
            if token.count <= 10, let number = Int(token) { return number }
            return 0
        }
    }

    fileprivate static func double(after key: String, in line: String) -> Double? {
        guard let found = line.range(of: key) else { return nil }
        let token = line[found.upperBound...].prefix(while: { $0.isASCII && ($0.isNumber || "-.+eE".contains($0)) })
        guard let value = Double(token.prefix(32)), value.isFinite else { return nil }
        return value
    }

    /// `text` cut to `limit` bytes of UTF-8 at a scalar boundary.
    fileprivate static func bounded(_ text: Substring, bytes limit: Int = MediaSession.textLimit) -> String {
        var out = String.UnicodeScalarView()
        var used = 0
        for scalar in text.unicodeScalars {
            let width = UTF8.width(scalar)
            if used + width > limit { break }
            out.append(scalar)
            used += width
        }
        return String(out)
    }

    /// `AudioAttributes.usageToString`'s names and numbers.
    private static let usages: [String: Int] = [
        "USAGE_UNKNOWN": 0, "USAGE_MEDIA": 1, "USAGE_VOICE_COMMUNICATION": 2,
        "USAGE_VOICE_COMMUNICATION_SIGNALLING": 3, "USAGE_ALARM": 4, "USAGE_NOTIFICATION": 5,
        "USAGE_NOTIFICATION_RINGTONE": 6, "USAGE_NOTIFICATION_COMMUNICATION_REQUEST": 7,
        "USAGE_NOTIFICATION_COMMUNICATION_INSTANT": 8, "USAGE_NOTIFICATION_COMMUNICATION_DELAYED": 9,
        "USAGE_NOTIFICATION_EVENT": 10, "USAGE_ASSISTANCE_ACCESSIBILITY": 11,
        "USAGE_ASSISTANCE_NAVIGATION_GUIDANCE": 12, "USAGE_ASSISTANCE_SONIFICATION": 13, "USAGE_GAME": 14,
        "USAGE_VIRTUAL_SOURCE": 15, "USAGE_ASSISTANT": 16, "USAGE_CALL_ASSISTANT": 17,
        "USAGE_EMERGENCY": 1000, "USAGE_SAFETY": 1001, "USAGE_VEHICLE_STATUS": 1002, "USAGE_ANNOUNCEMENT": 1003,
    ]

    /// The usage a name or a number in an `audioAttrs` line stands for; -1
    /// for a usage the host does not know, which does not count as media.
    private static func usage(in line: String) -> Int {
        guard let found = line.range(of: "usage=") else { return 0 }
        let token = line[found.upperBound...].prefix(while: { !$0.isWhitespace })
        if let known = usages[String(token.prefix(64))] { return known }
        if token.count <= 10, let number = Int(token) { return number }
        return -1
    }

    /// One session being read.
    private struct Builder {
        var identity: String
        var indent: Int
        var userId = 0
        var package: String?
        var active = true
        var hasActive = false
        var hasState = false
        var state = AndroidPlayback.none
        var positionMs: Int64 = -1
        var speed = 1.0
        var updatedMs: Int64 = 0
        var actions = MediaActions()
        var hasUsage = false
        var usage = 0
        var hasVolume = false
        var playbackType = MediaSession.localPlayback
        var hasMetadata = false
        var title = ""
        var artist = ""
        var album = ""

        init(identity: String, indent: Int) {
            self.identity = MediaSessionDump.bounded(Substring(identity), bytes: 2 * MediaSession.textLimit)
            self.indent = indent
        }

        /// A line of the session's body. The first line that names a field
        /// is the one that counts.
        mutating func read(_ line: String) {
            if line.hasPrefix("package="), package == nil {
                let name = String(line.dropFirst("package=".count))
                if MediaSession.isPackageName(name) { package = name }
            } else if line.hasPrefix("active="), !hasActive,
                      line.hasPrefix("active=true") || line.hasPrefix("active=false") {
                hasActive = true
                active = line.hasPrefix("active=true")
            } else if line.hasPrefix("state="), !hasState {
                hasState = true
                readState(line)
            } else if line.hasPrefix("audioAttrs="), !hasUsage {
                hasUsage = true
                usage = MediaSessionDump.usage(in: line)
            } else if line.hasPrefix("volumeType="), !hasVolume {
                hasVolume = true
                playbackType = MediaSessionDump.playbackType(in: line)
            } else if line.hasPrefix("metadata:"), !hasMetadata {
                hasMetadata = true
                readMetadata(line)
            }
        }

        /// `state=PlaybackState {state=PLAYING(3), position=1, buffered
        /// position=0, speed=1.0, updated=2, actions=3, ...}`. The key names carry their
        /// separator, so `buffered position=` and `custom actions=` are not
        /// taken for `position=` and `actions=`.
        private mutating func readState(_ line: String) {
            guard line.contains("{") else { return }
            if let value = MediaSessionDump.stateCode(in: line) { state = Int(clamping: value) }
            if let value = MediaSessionDump.int(after: ", position=", in: line) { positionMs = value }
            if let value = MediaSessionDump.double(after: ", speed=", in: line) { speed = value }
            if let value = MediaSessionDump.int(after: ", updated=", in: line) { updatedMs = max(value, 0) }
            if let found = line.range(of: ", actions=") {
                let digits = line[found.upperBound...].prefix(while: { $0.isASCII && $0.isNumber })
                if let value = UInt64(digits.prefix(20)) { actions = MediaActions(rawValue: value) }
            }
        }

        /// `metadata: size=3, description=Title, Artist, Album`: a media
        /// description, which joins title, subtitle and description with
        /// ", ". With exactly two separators the three are the title, artist
        /// and album; with any other number the whole text is the title,
        /// because a title may hold a comma and the split would guess. A part
        /// that prints as "null" is empty.
        private mutating func readMetadata(_ line: String) {
            guard let found = line.range(of: "description=") else { return }
            let text = line[found.upperBound...]
            let parts = text.components(separatedBy: ", ")
            if parts.count == 3 {
                title = Self.field(parts[0])
                artist = Self.field(parts[1])
                album = Self.field(parts[2])
            } else {
                // The whole text is the title, less the parts that print as
                // "null" at its ends. Text remains, so at most two of the
                // three fields are missing, and no more parts than that are
                // taken, trailing ones first: four parts that all print
                // "null" are a title that says so.
                var whole = parts[...]
                var missing = 0
                while whole.count > 1, missing < 2, whole.last == "null" { whole = whole.dropLast(); missing += 1 }
                while whole.count > 1, missing < 2, whole.first == "null" { whole = whole.dropFirst(); missing += 1 }
                title = Self.field(whole.joined(separator: ", "))
            }
        }

        private static func field(_ text: String) -> String {
            text == "null" ? "" : MediaSessionDump.bounded(Substring(text))
        }

        func entry() -> Entry? {
            guard let package else { return nil }
            let session = MediaSession(
                package: package, state: state, positionMs: positionMs, speed: speed, updatedMs: updatedMs,
                actions: actions, usage: usage, playbackType: playbackType, title: title, artist: artist,
                album: album, source: .dump)
            return Entry(
                session: session, identity: identity, userId: userId, active: active, isMediaButton: false)
        }
    }
}
