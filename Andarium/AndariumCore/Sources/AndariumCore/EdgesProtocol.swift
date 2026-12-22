// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

// The whole screen's request to Android and its answer: the wire between the
// host and the display edges helper in the image (the helper's own copy is
// `android/lineage-24/overlay/edges`). The host writes one line into the
// Settings.Global key `kernarium_display_edges` over adb and reads one line
// from the system property `sys.kernarium.edges.state`. Both sides test against
// `tests/unit/andarium/fixtures/edges-golden.txt`, which also says what each
// vector is.

public enum EdgesProtocol {
    /// The highest version the host speaks; the host sends the lower of this
    /// and the image's (`SystemInfo.displayEdges`).
    public static let version = 1
    public static let requestKey = "kernarium_display_edges"
    public static let answerProperty = "sys.kernarium.edges.state"
    /// The longest request line, in bytes.
    public static let maximumRequestBytes = 116
    /// The longest answer the helper writes, in bytes.
    public static let maximumAnswerBytes = 64
}

/// A shape Android is told, in guest display pixels at the display's rotation
/// 0: the top piece (the sensor housing), the band at the bottom (the strip
/// the home indicator keeps) and the corners. The values are anchored to the
/// centre and the edges, so the display's size is not in it and a resize
/// needs no new shape.
public struct EdgesBody: Equatable, Hashable, Sendable {
    public enum Anchor: Character, Equatable, Hashable, Sendable {
        /// From the display's centre; the default, which the text omits.
        case centre = "c"
        /// From the left edge.
        case left = "l"
        /// From the right edge.
        case right = "r"
    }

    /// The top piece. `x` is its centre from the display's centre, or its
    /// near side from the edge `anchor` names; `y` is from the top edge.
    public struct Top: Equatable, Hashable, Sendable {
        public var anchor: Anchor
        public var x: Int
        public var y: Int
        public var width: Int
        public var height: Int

        public init(anchor: Anchor = .centre, x: Int, y: Int, width: Int, height: Int) {
            self.anchor = anchor
            self.x = x
            self.y = y
            self.width = width
            self.height = height
        }
    }

    /// The band at the bottom, centred: `width` wide and `height` deep from
    /// the bottom edge.
    public struct Band: Equatable, Hashable, Sendable {
        public var width: Int
        public var height: Int

        public init(width: Int, height: Int) {
            self.width = width
            self.height = height
        }
    }

    public var top: Top?
    public var band: Band?
    /// The radii of the top and the bottom corners.
    public var topRadius: Int
    public var bottomRadius: Int
    /// The corner padding of the status bar's content.
    public var padding: Int

    public init(top: Top? = nil, band: Band? = nil, topRadius: Int, bottomRadius: Int, padding: Int) {
        self.top = top
        self.band = band
        self.topRadius = topRadius
        self.bottomRadius = bottomRadius
        self.padding = padding
    }

    /// The corner padding of the status bar's content for a top radius in
    /// pixels: where Android's corner circle crosses the 45 degree line.
    public static func padding(forTopRadius radius: Int) -> Int {
        guard radius > 0 else { return 0 }
        return Int((Double(radius) * (1 - 0.5.squareRoot())).rounded(.up))
    }

    /// The canonical text: no leading zeros, no `-0`, and the default anchor
    /// left out. The host and the helper hash these bytes.
    public var canonical: String {
        var text = "top="
        if let top {
            let prefix = top.anchor == .centre ? "" : "\(top.anchor.rawValue):"
            text += "\(prefix)\(top.x),\(top.y),\(top.width),\(top.height)"
        } else {
            text += "-"
        }
        text += " bottom="
        if let band { text += "\(band.width),\(band.height)" } else { text += "-" }
        return text + " rt=\(topRadius) rb=\(bottomRadius) pad=\(padding)"
    }

    /// The body a request line carries, read with the grammar of the
    /// protocol: the fields in order, one space between them, at most five
    /// digits a number. Nil for anything else.
    public init?(parsing text: String) {
        var reader = EdgesText(text)
        guard let top = reader.field("top="), let band = reader.field("bottom="),
              let rt = reader.field("rt="), let rb = reader.field("rb="), let pad = reader.lastField("pad="),
              reader.isAtEnd else { return nil }
        let parsedTop: Top?
        if top == "-" {
            parsedTop = nil
        } else {
            var anchor = Anchor.centre
            var numbers = Substring(top)
            if let colon = numbers.firstIndex(of: ":") {
                guard numbers.distance(from: numbers.startIndex, to: colon) == 1,
                      let kind = Anchor(rawValue: numbers[numbers.startIndex]) else { return nil }
                anchor = kind
                numbers = numbers[numbers.index(after: colon)...]
            }
            let parts = numbers.split(separator: ",", omittingEmptySubsequences: false)
            guard parts.count == 4, let x = EdgesText.signed(parts[0]), let y = EdgesText.unsigned(parts[1]),
                  let w = EdgesText.unsigned(parts[2]), let h = EdgesText.unsigned(parts[3]) else { return nil }
            parsedTop = Top(anchor: anchor, x: x, y: y, width: w, height: h)
        }
        let parsedBand: Band?
        if band == "-" {
            parsedBand = nil
        } else {
            let parts = band.split(separator: ",", omittingEmptySubsequences: false)
            guard parts.count == 2, let w = EdgesText.unsigned(parts[0]), let h = EdgesText.unsigned(parts[1])
            else { return nil }
            parsedBand = Band(width: w, height: h)
        }
        guard let topRadius = EdgesText.unsigned(Substring(rt)), let bottomRadius = EdgesText.unsigned(Substring(rb)),
              let padding = EdgesText.unsigned(Substring(pad)) else { return nil }
        self.init(top: parsedTop, band: parsedBand, topRadius: topRadius, bottomRadius: bottomRadius, padding: padding)
    }
}

/// What a request asks for: a body, or `off`.
public enum EdgesPayload: Equatable, Hashable, Sendable {
    case shape(EdgesBody)
    case off

    /// The canonical body, or `off`.
    public var canonical: String {
        switch self {
        case .shape(let body): body.canonical
        case .off: "off"
        }
    }

    /// The first 8 lower case hex digits of SHA-256 over the canonical body's
    /// ASCII bytes. It guards against accident, not attack.
    public var digest: String {
        let digits = Array("0123456789abcdef".utf8)
        let bytes = SHA256.hash(data: Data(canonical.utf8)).prefix(4)
        return String(decoding: bytes.flatMap { [digits[Int($0 >> 4)], digits[Int($0 & 15)]] }, as: UTF8.self)
    }

    /// Whether the helper tells Android something: a body, and not `off`.
    public var body: EdgesBody? {
        if case .shape(let body) = self { return body }
        return nil
    }
}

/// One request line: `v=1 n=<id> g=<generation> m=<mode> <body|off>`.
public struct EdgesRequest: Equatable, Sendable {
    public enum Mode: String, Equatable, Sendable {
        /// May commit a change of the overlay.
        case apply = "a"
        /// Only verifies what is in force.
        case check = "c"
    }

    /// Fresh for every request: 8 lower case hex digits.
    public var id: String
    /// The host's layout generation, 1 to 99999.
    public var generation: Int
    public var mode: Mode
    public var payload: EdgesPayload

    /// Nil where the id is not 8 lower case hex digits, the generation is not
    /// 1 to 99999, or the line would be longer than the protocol allows.
    public init?(id: String, generation: Int, mode: Mode, payload: EdgesPayload) {
        guard EdgesText.isID(id), (1...99999).contains(generation) else { return nil }
        self.id = id
        self.generation = generation
        self.mode = mode
        self.payload = payload
        guard line.utf8.count <= EdgesProtocol.maximumRequestBytes else { return nil }
    }

    public var line: String {
        "v=\(EdgesProtocol.version) n=\(id) g=\(generation) m=\(mode.rawValue) \(payload.canonical)"
    }

    /// A fresh id: 8 lower case hex digits from `generator`.
    public static func freshID(using generator: inout some RandomNumberGenerator) -> String {
        String(format: "%08x", UInt32.random(in: .min ... .max, using: &generator))
    }

    /// A fresh id from the system's generator.
    public static func randomID() -> String {
        var generator = SystemRandomNumberGenerator()
        return freshID(using: &generator)
    }

    /// What a line is to the helper.
    public enum Parsed: Equatable, Sendable {
        case request(EdgesRequest)
        /// The answer that refuses it.
        case refused(EdgesAnswer)
    }

    /// The line as the helper reads it (the helper's grammar, which the golden
    /// vectors pin): the request, or the answer that refuses it. The version
    /// is read first, whatever follows it; then the length; then the fields
    /// in order, the id and the generation echoed in a refusal once they have
    /// been read.
    public static func parse(_ line: String) -> Parsed {
        func refusal(_ reason: EdgesAnswer.Refusal, id: String? = nil, generation: Int? = nil) -> Parsed {
            .refused(EdgesAnswer(
                subject: id.map { .request($0) } ?? .none, generation: generation, digest: .none, state: .refused(reason)))
        }
        let firstToken = line.prefix { $0 != " " }
        guard firstToken.hasPrefix("v="), EdgesText.isDigits(firstToken.dropFirst(2), upTo: 5) else {
            return refusal(.syntax)
        }
        guard firstToken == "v=\(EdgesProtocol.version)" else { return refusal(.version) }
        guard line.utf8.count <= EdgesProtocol.maximumRequestBytes else { return refusal(.syntax) }
        var reader = EdgesText(line)
        _ = reader.field("v=")
        guard let id = reader.field("n="), EdgesText.isID(id) else { return refusal(.syntax) }
        guard let generationText = reader.field("g="), EdgesText.isDigits(Substring(generationText), upTo: 5),
              let generation = Int(generationText) else { return refusal(.syntax, id: id) }
        guard let modeText = reader.field("m="), modeText.count == 1, let mode = Mode(rawValue: modeText) else {
            return refusal(.syntax, id: id, generation: generation)
        }
        let rest = reader.rest
        let payload: EdgesPayload
        if rest == "off" {
            payload = .off
        } else if let body = EdgesBody(parsing: String(rest)) {
            payload = .shape(body)
        } else {
            return refusal(.syntax, id: id, generation: generation)
        }
        guard let request = EdgesRequest(id: id, generation: generation, mode: mode, payload: payload) else {
            return refusal(.syntax, id: id, generation: generation)
        }
        return .request(request)
    }
}

/// The helper's answer: `v=1 n=<id|boot|-> g=<generation|-> d=<digest|off|-> s=<state>`.
public struct EdgesAnswer: Equatable, Sendable {
    /// Whose answer it is.
    public enum Subject: Equatable, Sendable {
        /// The answer to the request with this id.
        case request(String)
        /// The helper's own answer at boot, which the host does not read: it
        /// counts only on the answer to its own request.
        case boot
        case none
    }

    public enum Digest: Equatable, Sendable {
        case value(String)
        case off
        case none
    }

    public enum Refusal: String, Equatable, Sendable {
        case syntax, version, range, busy, quarantined
    }

    public enum Failure: String, Equatable, Sendable {
        case commit, verify
    }

    public enum State: Equatable, Sendable {
        /// The job has started on the request; the final state follows.
        case pending
        /// The body is in force and was verified, under the answer's generation.
        case applied
        /// A check found the shape no longer in force; nothing was changed.
        case lost
        /// An `off` request was carried out.
        case off
        case refused(Refusal)
        case error(Failure)

        public var text: String {
            switch self {
            case .pending: "pending"
            case .applied: "applied"
            case .lost: "lost"
            case .off: "off"
            case .refused(let reason): "refused:\(reason.rawValue)"
            case .error(let failure): "error:\(failure.rawValue)"
            }
        }

        public init?(text: String) {
            switch text {
            case "pending": self = .pending
            case "applied": self = .applied
            case "lost": self = .lost
            case "off": self = .off
            default:
                let parts = text.split(separator: ":", omittingEmptySubsequences: false)
                guard parts.count == 2 else { return nil }
                if parts[0] == "refused", let reason = Refusal(rawValue: String(parts[1])) {
                    self = .refused(reason)
                } else if parts[0] == "error", let failure = Failure(rawValue: String(parts[1])) {
                    self = .error(failure)
                } else {
                    return nil
                }
            }
        }

        /// The helper will write nothing more for the request.
        public var isFinal: Bool { self != .pending }
    }

    public var subject: Subject
    public var generation: Int?
    public var digest: Digest
    public var state: State

    public init(subject: Subject, generation: Int?, digest: Digest, state: State) {
        self.subject = subject
        self.generation = generation
        self.digest = digest
        self.state = state
    }

    public var line: String {
        let id: String
        switch subject {
        case .request(let value): id = value
        case .boot: id = "boot"
        case .none: id = "-"
        }
        let digestText: String
        switch digest {
        case .value(let value): digestText = value
        case .off: digestText = "off"
        case .none: digestText = "-"
        }
        return "v=\(EdgesProtocol.version) n=\(id) g=\(generation.map(String.init) ?? "-") d=\(digestText) s=\(state.text)"
    }

    /// An answer read from the property's text: one ASCII line, at most 64
    /// bytes, and after it at most one line ending (LF or CRLF). Nil for
    /// anything the helper does not write: another version, a field out of
    /// order, an id or digest that is not 8 lower case hex digits, a generation
    /// of more than five digits, an answer over 64 bytes, a byte that is not
    /// printable ASCII or a second line ending (a flood of them, U+2028).
    public init?(parsing text: String) {
        self.init(parsingOutput: Data(text.utf8))
    }

    /// An answer read from what the shell printed, bounded and checked as
    /// bytes before any of it becomes text.
    public init?(parsingOutput output: Data) {
        guard let text = EdgesShell.singleLine(output, atMost: EdgesProtocol.maximumAnswerBytes) else { return nil }
        let line = Substring(text)
        var reader = EdgesText(String(line))
        guard reader.field("v=") == "\(EdgesProtocol.version)", let id = reader.field("n="),
              let generation = reader.field("g="), let digest = reader.field("d="), let state = reader.lastField("s="),
              reader.isAtEnd else { return nil }
        let subject: Subject
        if id == "-" {
            subject = .none
        } else if id == "boot" {
            subject = .boot
        } else if EdgesText.isID(id) {
            subject = .request(id)
        } else {
            return nil
        }
        let parsedGeneration: Int?
        if generation == "-" {
            parsedGeneration = nil
        } else if EdgesText.isDigits(Substring(generation), upTo: 5), let value = Int(generation) {
            parsedGeneration = value
        } else {
            return nil
        }
        let parsedDigest: Digest
        if digest == "-" {
            parsedDigest = .none
        } else if digest == "off" {
            parsedDigest = .off
        } else if EdgesText.isID(digest) {
            parsedDigest = .value(digest)
        } else {
            return nil
        }
        guard let parsedState = State(text: state) else { return nil }
        self.init(subject: subject, generation: parsedGeneration, digest: parsedDigest, state: parsedState)
    }
}

/// The reader of the protocol's text: fields of one space between them.
struct EdgesText {
    private var remaining: Substring

    init(_ text: String) {
        remaining = Substring(text)
    }

    var isAtEnd: Bool { remaining.isEmpty }
    var rest: Substring { remaining }

    /// The value of the next field, which starts with `name`, and ends at a
    /// space that is consumed; nil if the text does not continue so.
    mutating func field(_ name: String) -> String? {
        guard remaining.hasPrefix(name) else { return nil }
        let after = remaining.dropFirst(name.count)
        guard let space = after.firstIndex(of: " ") else { return nil }
        let value = after[..<space]
        guard !value.contains(where: \.isWhitespace) else { return nil }
        remaining = after[after.index(after: space)...]
        return String(value)
    }

    /// The last field: its value runs to the end of the text.
    mutating func lastField(_ name: String) -> String? {
        guard remaining.hasPrefix(name) else { return nil }
        let value = remaining.dropFirst(name.count)
        guard !value.contains(where: \.isWhitespace) else { return nil }
        remaining = ""
        return String(value)
    }

    static func isDigits(_ text: Substring, upTo limit: Int) -> Bool {
        (1...limit).contains(text.count) && text.allSatisfy { $0 >= "0" && $0 <= "9" }
    }

    static func isID(_ text: String) -> Bool {
        text.utf8.count == 8 && text.utf8.allSatisfy { ($0 >= 0x30 && $0 <= 0x39) || ($0 >= 0x61 && $0 <= 0x66) }
    }

    /// One to five digits.
    static func unsigned(_ text: Substring) -> Int? {
        isDigits(text, upTo: 5) ? Int(text) : nil
    }

    /// An optional minus sign and one to five digits.
    static func signed(_ text: Substring) -> Int? {
        if text.hasPrefix("-") { return unsigned(text.dropFirst()).map { -$0 } }
        return unsigned(text)
    }
}

/// The guest shell command that carries one request, and what its results
/// mean. One adb shell does the whole exchange: the user check, the write of
/// the key and a bounded wait for the helper's answer to this request's id
/// and generation, so an answer is never read from an earlier connection.
public enum EdgesShell {
    /// From the write to the final answer: a normal apply, with owed work
    /// settled first (the job's start, two commit spacings and a
    /// verification). An answer after it is a failure, healed at the next
    /// trigger.
    public static let answerLimit = Duration.seconds(30)
    /// The adb shell's own limit, above the answer's.
    public static let shellLimit = Duration.seconds(35)
    /// How many times the loop reads the property, 0.1 s apart.
    static let readCount = 300

    /// The command for `request`. The current user must be 0 and the only
    /// one running, or nothing is written (`ineligible`, status 5). The loop
    /// reads the property every 0.1 s, `readCount` times, for this request's
    /// id and generation: the final answer's line, status 0; no final answer
    /// ends `timeout <seen-pending> <state>` (4), where the first is 1 if the
    /// helper answered `pending` and 0 if it did not, and the second the
    /// property's last text; a failed write is `noput` (6).
    public static func command(for request: EdgesRequest) -> String {
        let prefix = "v=\(EdgesProtocol.version) n=\(request.id) g=\(request.generation) "
        return "u=$(am get-current-user); r=$(pm list users | grep -c running); "
            + "if [ \"$u\" != 0 ] || [ \"$r\" != 1 ]; then echo \"ineligible $u $r\"; exit 5; fi; "
            + "settings put global \(EdgesProtocol.requestKey) '\(request.line)' || { echo noput; exit 6; }; "
            + "i=0; p=0; while [ $i -lt \(readCount) ]; do s=$(getprop \(EdgesProtocol.answerProperty)); "
            + "case \"$s\" in \"\(prefix)\"*\" s=pending\") p=1;; \"\(prefix)\"*) echo \"$s\"; exit 0;; esac; "
            + "i=$((i+1)); sleep 0.1; done; echo \"timeout $p $s\"; exit 4"
    }

    /// What one run of the command came to.
    public enum Outcome: Equatable, Sendable {
        /// The final answer to the request (never `pending`).
        case answer(EdgesAnswer)
        /// No final answer within the limit: whether `pending` was seen, and
        /// what the property held.
        case timedOut(pendingSeen: Bool, state: String)
        /// The user check failed: the current user and the number of users
        /// running. Nothing was written.
        case ineligible(user: String, running: String)
        /// The key could not be written.
        case notWritten
        /// Any other output or status: the output.
        case unexpected(String)
    }

    /// The most one run of the command prints: an answer is at most 64 bytes,
    /// and the other lines name the property's text (91 bytes at most) after
    /// a word, each with one line ending.
    public static let maximumOutputBytes = 192

    /// The one line `output` holds, as text: at most `limit` raw bytes besides
    /// one line ending (LF or CRLF) at the end, every byte printable ASCII.
    /// Nil for more, for a second line ending, for any other control byte and
    /// for any byte over 0x7E (U+2028 is three of them). The checks are on the
    /// bytes, before any Unicode handling.
    static func singleLine(_ output: Data, atMost limit: Int = maximumOutputBytes) -> String? {
        guard output.count <= limit + 2 else { return nil }
        var bytes = output[...]
        if bytes.last == 0x0A {
            bytes = bytes.dropLast()
            if bytes.last == 0x0D { bytes = bytes.dropLast() }
        }
        guard bytes.count <= limit, bytes.allSatisfy({ $0 >= 0x20 && $0 <= 0x7E }) else { return nil }
        return String(decoding: bytes, as: UTF8.self)
    }

    /// The meaning of a result: the exit status (nil for a stream that ended
    /// without one) and what the command printed.
    public static func outcome(status: Int?, output: String) -> Outcome {
        outcome(status: status, stdout: Data(output.utf8))
    }

    /// The meaning of a result, from the bytes the shell printed: anything
    /// that is not one short ASCII line is unexpected (`singleLine`).
    public static func outcome(status: Int?, stdout: Data) -> Outcome {
        guard let line = singleLine(stdout) else { return .unexpected("output that is not one short line") }
        func after(_ word: String) -> String? {
            guard line == word || line.hasPrefix(word + " ") else { return nil }
            return String(line.dropFirst(word.count)).trimmingCharacters(in: .whitespaces)
        }
        switch status {
        case 0:
            if let answer = EdgesAnswer(parsing: line), answer.state.isFinal { return .answer(answer) }
        case 4:
            if let rest = after("timeout") {
                // The word is followed by `0` or `1`, and then by the property's text, which may be empty.
                let flag = rest.prefix { $0 != " " }
                if flag == "0" || flag == "1" {
                    let state = rest.dropFirst(flag.count).trimmingCharacters(in: .whitespaces)
                    return .timedOut(pendingSeen: flag == "1", state: state)
                }
            }
        case 5:
            if let counts = after("ineligible") {
                let parts = counts.split(separator: " ", omittingEmptySubsequences: false)
                if parts.count == 2 { return .ineligible(user: String(parts[0]), running: String(parts[1])) }
            }
        case 6:
            if line == "noput" { return .notWritten }
        default:
            break
        }
        return .unexpected(line)
    }
}
