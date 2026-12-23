// SPDX-License-Identifier: GPL-2.0-or-later

/// The guided setup of the reads after the person turns the Clipboard switch on, as a sheet drives it: start, the
/// first paste, its result, Settings, back in front, done or skipped. iOS has the row "Paste from Other Apps" only
/// once it has asked, and no call that reads no content says what the setting is, so the first paste is a step of
/// it: one read, which the sheet's button makes and the switch does not, and whose answer is told by its time
/// (`ClipboardHost.iOSAsked`).
public struct ClipboardSetup: Equatable, Sendable {
    /// What one read showed.
    public enum Outcome: Equatable, Sendable {
        /// The text came without a question.
        case allowed
        /// Nothing came, and iOS did not ask, although it has asked before.
        case denied
        /// iOS asked the person, whatever the answer was.
        case asked
    }

    public enum Step: Equatable, Sendable {
        /// Not started, or there is nothing to guide: the reads are allowed, or the person has been to Settings and
        /// the next copy shows what holds.
        case idle
        /// No text of another application is there to read, or what was there could not be read before iOS had ever
        /// asked. The first copy made later shows what holds.
        case nothingToPaste
        /// Another application's text is there, for the first paste.
        case readyToPaste
        case pasting
        case result(Outcome)
        /// The person went to Settings.
        case inSettings
        /// Back from Settings. Nothing is claimed of what was done there; the next copy shows what holds.
        case returned
        case done
        case skipped
    }

    /// What a look that reads no content found.
    public struct Look: Equatable, Sendable {
        /// The pasteboard holds text.
        public var hasStrings: Bool
        /// The application wrote what is there itself.
        public var ownWrite: Bool

        public init(hasStrings: Bool, ownWrite: Bool) {
            self.hasStrings = hasStrings
            self.ownWrite = ownWrite
        }

        var otherText: Bool { hasStrings && !ownWrite }
    }

    /// How the first paste ended.
    public struct Read: Equatable, Sendable {
        /// Milliseconds.
        public var took: Int64
        public var hasText: Bool
        /// The read ran into the background.
        public var background: Bool
        /// Another copy came during the read, or what was there was gone before it.
        public var changed: Bool

        public init(took: Int64, hasText: Bool, background: Bool = false, changed: Bool = false) {
            self.took = took
            self.hasText = hasText
            self.background = background
            self.changed = changed
        }
    }

    public private(set) var step = Step.idle

    public init() {}

    /// The person turned the switch on. Nothing starts unless the application is active. `last` is what the last
    /// read showed, and `iOSHasAsked` whether iOS has ever asked on this device: before it has, there is no row in
    /// Settings, and so no result to show.
    public mutating func start(_ look: Look, active: Bool, last: ClipboardAccessPreference.State, iOSHasAsked: Bool) {
        guard step == .idle, active else { return }
        switch (last, iOSHasAsked) {
        case (.allowed, _), (.unknown, true): break
        case (.asked, true): step = .result(.asked)
        case (.denied, true): step = .result(.denied)
        case (_, false): step = look.otherText ? .readyToPaste : .nothingToPaste
        }
    }

    /// The first paste. True says that the caller reads now; before the application is active nothing is read, as a
    /// question would cover the launch.
    public mutating func paste(active: Bool) -> Bool {
        guard step == .readyToPaste, active else { return false }
        step = .pasting
        return true
    }

    /// The read is over. Returns what it showed of the setting. A read into the background or of another copy shows
    /// nothing and leaves the paste to be made again; an empty answer before iOS has ever asked is no denial.
    public mutating func pasted(_ read: Read, iOSHasAsked: Bool) -> Outcome? {
        guard step == .pasting else { return nil }
        guard !read.background, !read.changed else {
            step = .readyToPaste
            return nil
        }
        let asked = ClipboardHost.iOSAsked(took: read.took, background: false)
        guard asked || read.hasText || iOSHasAsked else {
            step = .nothingToPaste
            return nil
        }
        let outcome: Outcome = asked ? .asked : read.hasText ? .allowed : .denied
        step = .result(outcome)
        return outcome
    }

    /// A run's read showed this to a setup that still waits for its first paste: the first copy made after the switch
    /// was turned on.
    public mutating func observed(_ outcome: Outcome) {
        switch step {
        case .nothingToPaste, .readyToPaste: step = .result(outcome)
        case .idle, .pasting, .result, .inSettings, .returned, .done, .skipped: break
        }
    }

    /// Settings, offered where the read was not let through. True says that the caller opens them.
    public mutating func openSettings() -> Bool {
        switch step {
        case .result(.denied), .result(.asked), .returned:
            step = .inSettings
            return true
        case .idle, .nothingToPaste, .readyToPaste, .pasting, .result(.allowed), .inSettings, .done, .skipped:
            return false
        }
    }

    /// The application is active again, with what a look finds now.
    public mutating func becameActive(_ look: Look) {
        switch step {
        case .inSettings: step = .returned
        case .nothingToPaste where look.otherText: step = .readyToPaste
        case .idle, .nothingToPaste, .readyToPaste, .pasting, .result, .returned, .done, .skipped: break
        }
    }

    public mutating func finish() {
        guard step != .idle, step != .skipped else { return }
        step = .done
    }

    public mutating func skip() {
        guard step != .idle, step != .done else { return }
        step = .skipped
    }
}
