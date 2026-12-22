// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

/// What the application chose for the start of a session, in a small file
/// beside the runtime's session record (`session.txt`), so that a bug report
/// says whether a feature that changes how Android runs was on for the start
/// it describes. It holds one plain field per choice and nothing that identifies
/// the device or the person. It names the process and the second of the start
/// it describes, which is how a session record is known to be the one the
/// runtime wrote for that start (`belongs(to:)`). The next launch keeps it with
/// the session record (`PreviousSession`), and the bug report copies the two
/// together when they belong to each other (`BugReportAttachments`). A launch
/// that finds a start record and no session record of its own marks the start
/// `orphaned`, which belongs to no session whatever its process and time say.
///
/// `hosted` says only whether another application ran the process, and not
/// which one. An uncaught exception that ends the process adds its own name and
/// reason (`UncaughtException`, noted by `UncaughtExceptionNote`), which the
/// system's crash report does not give: it says only "abort() called".
public struct StartRecord: Equatable, Sendable {
    /// The first line. The first layout (`uml-start 1`) had no engine line and
    /// could carry the retired word `not-used-with-jit`; the app still reads
    /// it, so that an older record in a report parses, and a record read from
    /// it is written back as it was.
    public static let layout = "uml-start 2"
    private static let firstLayout = "uml-start 1"

    /// The longest a record is read: it has a few short lines.
    public static let maximumBytes = 1024

    /// The seconds a record may state: the whole numbers a time can hold
    /// exactly, so that a record read is written back as it was. A time past
    /// them is not a time any clock gave.
    public static let seconds = 0...(1 << 53)

    /// The engine a start ran on.
    public enum Engine: String, Equatable, Sendable, CaseIterable {
        /// The JIT engine.
        case jit
        /// The gadget engine: what runs when no debugger prepared the JIT's
        /// memory, or when the launch keeps the gadgets.
        case gadgets
    }

    /// What the start did about the JIT, when the person had turned it on and
    /// when not: the word says why a start did not use it.
    public enum Jit: String, Equatable, Sendable, CaseIterable {
        /// The start used the JIT.
        case used
        /// StikDebug left before it prepared the JIT, or none ever answered.
        case noDebugger = "no-debugger"
        /// The debugger could not prepare the JIT.
        case failed
        /// The prepared memory is for another CPU or memory setting.
        case otherSettings = "other-settings"
        /// The preparation had not finished.
        case stillPreparing = "still-preparing"
        /// A call to StikDebug from Home got no debugger in time.
        case timedOut = "timed-out"
        /// This copy of the application cannot use the JIT.
        case unsupported
        /// The launch states its engine, so the start asked nothing.
        case stated
    }

    /// How a start that went on without the JIT got past the question.
    public enum JitChoice: String, Equatable, Sendable, CaseIterable {
        /// The person answered "Start without JIT" for this start.
        case asked
        /// An earlier answer of this launch held.
        case remembered
    }

    /// The uncaught exception that ended the process after this start: what
    /// the exception itself carries, its name and its reason, each as one short
    /// line. Its user info and the stack are not kept. A reason that quotes a
    /// path of the application's container is cleaned where the bug report
    /// copies it (`BugReportAttachments`).
    public struct UncaughtException: Equatable, Sendable {
        /// The most of a name and of a reason that are kept, in bytes, so that
        /// a record stays within `StartRecord.maximumBytes`.
        public static let maximumNameBytes = 96
        public static let maximumReasonBytes = 480

        public let name: String
        public let reason: String

        public init(name: String, reason: String?) {
            let name = Self.oneLine(name, within: Self.maximumNameBytes)
            self.name = name.isEmpty ? "unnamed" : name
            self.reason = Self.oneLine(reason ?? "", within: Self.maximumReasonBytes)
        }

        /// `text` as one line: every run of white space and control characters
        /// is one space, and what is past `bytes` is cut at a character and
        /// ends with three dots.
        static func oneLine(_ text: String, within bytes: Int) -> String {
            var line = ""
            var spaced = false
            for character in text {
                let blank = character.unicodeScalars.allSatisfy {
                    $0.properties.isWhitespace || $0.properties.generalCategory == .control
                }
                if blank {
                    spaced = !line.isEmpty
                    continue
                }
                if spaced { line.append(" ") }
                spaced = false
                line.append(character)
            }
            guard line.utf8.count > bytes else { return line }
            let ellipsis = "..."
            var kept = ""
            for character in line {
                guard kept.utf8.count + character.utf8.count + ellipsis.utf8.count <= bytes else { break }
                kept.append(character)
            }
            return kept + ellipsis
        }
    }

    /// Whether the translated system libraries were on for the start.
    public var translatedLibraries: TranslatedLibrariesStart.Word
    /// The engine the start ran on, which is what ran and not what was asked
    /// for; nil in a record of the first layout, which did not say.
    public var engine: Engine?
    /// Whether the process ran inside another application's, as a container
    /// app loads the bundle into its own (`HostedRun`); nil in a record that
    /// does not say. It names no application: the report says only that the
    /// run was hosted.
    public var hosted: Bool?
    /// What the start did about the JIT; nil in a record that does not say.
    public var jit: Jit?
    /// How the start got past the question: nil when it did not meet it.
    public var jitChoice: JitChoice?
    /// The process that made the start.
    public var processID: Int
    /// When it made it, to the second, as the session record's own times are.
    public var at: Date
    /// Whether the next launch found this record with no session record of
    /// its own: the runtime never opened the session. Such a start stays
    /// unmatched, though a retained session's process and time may also fit.
    public var orphaned: Bool
    /// The uncaught exception that ended the process after this start, when
    /// one did; nil in a record that says none.
    public var exception: UncaughtException?

    public init(
        translatedLibraries: TranslatedLibrariesStart.Word, engine: Engine?, processID: Int, at: Date,
        orphaned: Bool = false, hosted: Bool? = nil, jit: Jit? = nil, jitChoice: JitChoice? = nil,
        exception: UncaughtException? = nil
    ) {
        self.translatedLibraries = translatedLibraries
        self.engine = engine
        self.hosted = hosted
        self.jit = jit
        self.jitChoice = jitChoice
        self.processID = processID
        self.at = Date(timeIntervalSince1970: at.timeIntervalSince1970.rounded(.down))
        self.orphaned = orphaned
        self.exception = exception
    }

    /// The file's text.
    public var text: String {
        // The first layout cannot say the engine, so a record read from it is
        // written as it was.
        let layout = engine == nil ? Self.firstLayout : Self.layout
        let engineLine = engine.map { "engine \($0.rawValue)\n" } ?? ""
        let hostedLine = hosted.map { "hosted \($0 ? 1 : 0)\n" } ?? ""
        let jitLine = jit.map { "jit \($0.rawValue)\n" } ?? ""
        let choiceLine = jitChoice.map { "jit-choice \($0.rawValue)\n" } ?? ""
        // The orphan mark stays the last line.
        let exceptionLines =
            exception.map { "exception \($0.name)\n" + ($0.reason.isEmpty ? "" : "reason \($0.reason)\n") } ?? ""
        return "\(layout)\ntranslated-libraries \(translatedLibraries.rawValue)\n\(engineLine)\(hostedLine)"
            + "\(jitLine)\(choiceLine)process \(processID)\nat \(Int(at.timeIntervalSince1970))\n" + exceptionLines
            + (orphaned ? "orphan 1\n" : "")
    }

    /// Whether `session` is the one the runtime wrote for this start: the same
    /// process, and begun no earlier than the start. A session that began
    /// before it is an earlier one's, and a record the runtime never wrote for
    /// this start (it ended first) has no session to belong to, nor has one a
    /// later launch found without a session of its own (`orphaned`).
    public func belongs(to session: SessionRecord) -> Bool {
        guard !orphaned, let started = session.started else { return false }
        return session.processID == processID && started >= at
    }

    /// Reads a record's text; nil when it is not one.
    public init?(text: String) {
        let lines = text.split(separator: "\n", omittingEmptySubsequences: true)
        let second = lines.first == Substring(Self.layout)
        guard second || lines.first == Substring(Self.firstLayout) else { return nil }
        var word: TranslatedLibrariesStart.Word?
        var engine: Engine?
        var hosted: Bool?
        var jit: Jit?
        var jitChoice: JitChoice?
        var process: Int?
        var seconds: Int?
        var orphan = false
        var exceptionName: String?
        var exceptionReason: String?
        for line in lines.dropFirst() {
            guard let space = line.firstIndex(of: " ") else { continue }
            let value = String(line[line.index(after: space)...])
            switch line[..<space] {
            case "translated-libraries": word = TranslatedLibrariesStart.Word(rawValue: value)
            case "engine" where second: engine = Engine(rawValue: value)
            case "hosted": hosted = ["0": false, "1": true][value]
            case "jit": jit = Jit(rawValue: value)
            case "jit-choice": jitChoice = JitChoice(rawValue: value)
            case "process": process = Int(value)
            case "at": seconds = Int(value)
            case "orphan": orphan = value == "1"
            case "exception": exceptionName = value
            case "reason": exceptionReason = value
            default: break
            }
        }
        // A record that does not say whose start it is cannot be told from
        // another's, so it is not one.
        guard let word, let process, let seconds, Self.seconds.contains(seconds) else { return nil }
        // The second layout says the engine and retired the word the first one
        // used for a start on the JIT.
        guard !second || (engine != nil && word != .notUsedWithJit) else { return nil }
        translatedLibraries = word
        self.engine = engine
        self.hosted = hosted
        self.jit = jit
        self.jitChoice = jitChoice
        processID = process
        at = Date(timeIntervalSince1970: TimeInterval(seconds))
        orphaned = orphan
        exception = exceptionName.map { UncaughtException(name: $0, reason: exceptionReason) }
    }

    /// The record at `url`, or nil when there is none, it is longer than
    /// `maximumBytes` or it is not a record.
    public static func read(at url: URL) -> StartRecord? {
        guard let data = BoundedFile.read(url, limit: maximumBytes), data.count <= maximumBytes,
            let text = String(data: data, encoding: .utf8)
        else { return nil }
        return StartRecord(text: text)
    }

    /// Writes the record, replacing the one there; false when it could not be
    /// written, which costs the bug report this one field and nothing else.
    /// The one there goes first, so that a write that fails leaves no earlier
    /// start's record to be read as this one's. A record that adds to this
    /// start's own (`UncaughtExceptionNote`) is written over it with
    /// `removingFirst: false`, so that a write that fails leaves the record
    /// there.
    @discardableResult
    public func write(to url: URL, removingFirst: Bool = true) -> Bool {
        if removingFirst { try? FileManager.default.removeItem(at: url) }
        do {
            try Data(text.utf8).write(to: url, options: .atomic)
            return true
        } catch {
            print("Andarium: the start record was not written: \(error.localizedDescription)")
            return false
        }
    }
}
