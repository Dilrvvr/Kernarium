// SPDX-License-Identifier: GPL-2.0-or-later

/// The guided setup of the reads after the person turns the Clipboard switch on, as a sheet drives it: start, the
/// first paste, its result, Settings, back in front, done or skipped. iOS has the row "Paste from Other Apps" only
/// once it has asked, and no call that reads no content says what the setting is, so the first paste is a step of
/// it: one read, which the sheet's button makes and the switch does not, and whose answer is told by its time
/// (`ClipboardHost.iOSAsked`). Where there is nothing to paste and iOS has never asked, a page with a Copy button
/// (`ClipboardCopyPage`) gives the first paste its text.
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
        /// Nothing is there, or only the application's own text: the first paste is of what the Copy page copies.
        case readyToCopy
        /// The Copy page is being served or is up.
        case copyPage
        case pasting
        case result(Outcome)
        /// The person went to Settings.
        case inSettings
        /// Back from Settings. Nothing is claimed of what was done there; the next copy shows what holds.
        case returned
        case done
        case skipped
    }

    /// The sheet's screens; a step without one shows no sheet.
    public enum Screen: Equatable, Sendable {
        /// The first paste, and iOS's question about it.
        case firstPaste
        /// Settings is what is left to do. `denied`: iOS refuses without asking.
        case settings(FirstStep, denied: Bool)
        case end(End)
    }

    /// The first paste, as the Settings screen tells it.
    public enum FirstStep: Equatable, Sendable {
        /// The setup began at Settings.
        case none
        /// Text came.
        case done
        /// Nothing came.
        case notDone
    }

    /// What the last screen has to say.
    public enum End: Equatable, Sendable {
        case allowed
        /// Back from Settings.
        case returned
        /// There was nothing to paste, and iOS asks at the first real copy.
        case later
    }

    /// What a look that reads no content found.
    public struct Look: Equatable, Sendable {
        /// The pasteboard holds text.
        public var hasStrings: Bool
        /// The application wrote what is there itself.
        public var ownWrite: Bool
        /// The pasteboard holds nothing at all.
        public var empty: Bool

        public init(hasStrings: Bool, ownWrite: Bool, empty: Bool = false) {
            self.hasStrings = hasStrings
            self.ownWrite = ownWrite
            self.empty = empty
        }

        var otherText: Bool { hasStrings && !ownWrite }
        /// A page's copy takes the place of nothing anybody would miss: what is the application's own is put back.
        var replaceable: Bool { empty || (hasStrings && ownWrite) }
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
    private var firstStep = FirstStep.none
    /// Whether the first paste is of the Copy page's text.
    private var copying = false
    /// The screen that stands while the person is in Settings.
    private var leftScreen: Screen?

    public init() {}

    public var screen: Screen? {
        switch step {
        case .readyToPaste, .readyToCopy, .copyPage, .pasting: .firstPaste
        case .result(.allowed): .end(.allowed)
        case .result(.asked): .settings(firstStep, denied: false)
        case .result(.denied): .settings(firstStep, denied: true)
        case .inSettings: leftScreen
        case .returned: .end(.returned)
        case .nothingToPaste: .end(.later)
        case .idle, .done, .skipped: nil
        }
    }

    /// Whether the first paste is being made: its buttons wait.
    public var busy: Bool { step == .pasting || step == .copyPage }

    /// The person turned the switch on. Nothing starts unless the application is active. `last` is what the last
    /// read showed, and `iOSHasAsked` whether iOS has ever asked on this device: before it has, there is no row in
    /// Settings, and so no result to show.
    public mutating func start(_ look: Look, active: Bool, last: ClipboardAccessPreference.State, iOSHasAsked: Bool) {
        guard step == .idle, active else { return }
        switch (last, iOSHasAsked) {
        case (.allowed, _), (.unknown, true): break
        case (.asked, true): step = .result(.asked)
        case (.denied, true): step = .result(.denied)
        case (_, false): step = look.otherText ? .readyToPaste : look.replaceable ? .readyToCopy : .nothingToPaste
        }
    }

    /// Home's line that iOS asks each time was tapped: the Settings step alone.
    public mutating func showSettings() {
        guard step == .idle || step == .done || step == .skipped else { return }
        firstStep = .none
        step = .result(.asked)
    }

    /// The first paste. True says that the caller reads now; before the application is active nothing is read, as a
    /// question would cover the launch.
    public mutating func paste(active: Bool) -> Bool {
        guard step == .readyToPaste, active else { return false }
        copying = false
        step = .pasting
        return true
    }

    /// The first paste where there is nothing to paste. True says that the caller opens the Copy page.
    public mutating func openCopyPage(active: Bool) -> Bool {
        guard step == .readyToCopy, active else { return false }
        copying = true
        step = .copyPage
        return true
    }

    /// A look taken before the page is shown: what another application has copied since is not overwritten.
    public mutating func looked(beforeCopyPage look: Look) {
        guard step == .copyPage, !look.replaceable else { return }
        step = look.otherText ? .readyToPaste : .nothingToPaste
    }

    /// The person closed the page.
    public mutating func copyPageClosed() {
        guard step == .copyPage else { return }
        step = .readyToCopy
    }

    /// The page could not be served or did not load.
    public mutating func copyPageFailed() {
        guard step == .copyPage else { return }
        step = .nothingToPaste
    }

    /// The page's button was tapped, as the change of the pasteboard shows. True says that the caller reads now.
    public mutating func copied(active: Bool) -> Bool {
        guard step == .copyPage, active else { return false }
        step = .pasting
        return true
    }

    /// The read is over. Returns what it showed of the setting. A read into the background or of another copy shows
    /// nothing and leaves the paste to be made again; an empty answer before iOS has ever asked is no denial.
    public mutating func pasted(_ read: Read, iOSHasAsked: Bool) -> Outcome? {
        guard step == .pasting else { return nil }
        guard !read.background, !read.changed else {
            step = copying ? .readyToCopy : .readyToPaste
            return nil
        }
        let asked = ClipboardHost.iOSAsked(took: read.took, background: false)
        guard asked || read.hasText || iOSHasAsked else {
            step = .nothingToPaste
            return nil
        }
        let outcome: Outcome = asked ? .asked : read.hasText ? .allowed : .denied
        firstStep = read.hasText ? .done : .notDone
        step = .result(outcome)
        return outcome
    }

    /// A run's read showed this to a setup that still waits for its first paste: the first copy made after the switch
    /// was turned on.
    public mutating func observed(_ outcome: Outcome) {
        switch step {
        case .nothingToPaste, .readyToPaste, .readyToCopy:
            firstStep = .none
            step = .result(outcome)
        case .idle, .copyPage, .pasting, .result, .inSettings, .returned, .done, .skipped: break
        }
    }

    /// Settings, offered where the read was not let through. True says that the caller opens them.
    public mutating func openSettings() -> Bool {
        switch step {
        case .result(.denied), .result(.asked), .returned:
            leftScreen = screen
            step = .inSettings
            return true
        case .idle, .nothingToPaste, .readyToPaste, .readyToCopy, .copyPage, .pasting, .result(.allowed), .inSettings,
            .done, .skipped:
            return false
        }
    }

    /// What a look finds now: taken when the application is active again, and after a paste that found the
    /// pasteboard changed or emptied.
    public mutating func becameActive(_ look: Look) {
        switch step {
        case .inSettings: step = .returned
        case .readyToPaste where !look.otherText: step = look.replaceable ? .readyToCopy : .nothingToPaste
        case .nothingToPaste where look.otherText, .readyToCopy where look.otherText: step = .readyToPaste
        case .readyToCopy where !look.replaceable: step = .nothingToPaste
        case .idle, .nothingToPaste, .readyToPaste, .readyToCopy, .copyPage, .pasting, .result, .returned, .done,
            .skipped:
            break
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
