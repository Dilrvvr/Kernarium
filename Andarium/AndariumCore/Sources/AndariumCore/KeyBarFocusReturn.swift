// SPDX-License-Identifier: GPL-2.0-or-later

/// Where VoiceOver's focus goes as Settings closes over the key bar: back to the bar's Settings key, which
/// the person pressed to open it. The system hands a sheet's presenter its own focus as the sheet goes, which
/// lands on Android's screen, so the bar is asked for the key once the sheet is gone, and asked once. The
/// request follows the sheet and VoiceOver's own notices of landings, and has an end in time: VoiceOver can
/// be slow to carry it out, but a request nobody answered does not stay open to act at a later change.
///
/// - `closing`: Settings' sheet starts to go. The display does not take VoiceOver's focus meanwhile
///   (`keeps`), and the landing the system makes as the sheet goes is waited out.
/// - `asking`: the sheet is gone; the bar is asked for the key, and has not yet named it in its focus state.
///   A landing then is the system's, which can come before the bar is updated, and is waited out.
/// - `named`: the bar's focus state names the key (`named()`). Any landing ends the request: the key itself, or
///   where the person went, the display's included (the system's own landing came before). Nothing is asked
///   again, and `bound` is its end if no landing answers it.
/// - Ending clears the hold on the display: the person's own move is never answered, however late.
///
/// A close that opens a page on Android's screen (Settings' row for Android's accessibility page) is
/// not answered with the key: the person is going to the page, and the display takes the focus as it
/// does where the bar was not there. The row dismisses the sheet and opens the page in one action, and
/// the sheet's going (`closing`) may come before or after the page's opening (`openingOnDisplay`), so
/// each order ends the request: the opening ends one that has begun and keeps one that has not from
/// beginning.
public struct KeyBarFocusReturn: Equatable, Sendable {
    /// What VoiceOver's notice of a landing says it landed on.
    public enum Landing: Equatable, Sendable {
        case display
        case elsewhere
    }

    /// What the bar is to do.
    public enum Step: Equatable, Sendable {
        /// Take VoiceOver's focus to the Settings key.
        case ask
    }

    public enum State: Equatable, Sendable {
        case idle
        /// The sheet is going; nothing has been asked.
        case closing
        /// The bar was asked once, and has not named the key yet.
        case asking
        /// The bar's focus state names the key, and no landing has answered it.
        case named
    }

    /// How long a request may stay open from its ask. VoiceOver reaches the key within a second of it; the
    /// rest leaves room for a slow device.
    public static let bound = Duration.seconds(2)

    public private(set) var state = State.idle

    /// A page is opening on Android's screen as Settings closes, and the close that follows, if it has
    /// not come yet, asks nothing. It ends with that close (`closed`) and with `ended`.
    private var pageOpening = false

    public init() {}

    /// The display stays out of VoiceOver's focus: a request is under way.
    public var keeps: Bool { state != .idle }

    /// The bar's focus state is to name the Settings key: the request is asked and unanswered.
    public var asking: Bool { state == .asking || state == .named }

    /// The sheet starts to go. `canAsk` is false where something else has the focus to give (a card, an
    /// alert, a busy screen, another sheet, a pause for space, the run's sentence still being spoken), or the
    /// bar is not there, or VoiceOver is not running.
    public mutating func closing(canAsk: Bool) {
        state = canAsk && !pageOpening ? .closing : .idle
    }

    /// Settings opens a page on Android's screen and goes: the person's focus is for the page, and the
    /// Settings key is not asked for, whether the sheet has started to go or not.
    public mutating func openingOnDisplay() {
        pageOpening = true
        state = .idle
    }

    /// The sheet is gone. `canAsk` is asked again, as the sheet's going may have let something take its place.
    public mutating func closed(canAsk: Bool) -> Step? {
        defer { pageOpening = false }
        guard state == .closing else { return nil }
        guard canAsk else {
            state = .idle
            return nil
        }
        state = .asking
        return .ask
    }

    /// The bar's focus state names the Settings key.
    public mutating func named() {
        if state == .asking { state = .named }
    }

    /// VoiceOver reports where its focus landed.
    public mutating func landed(_ landing: Landing) {
        switch (state, landing) {
        case (.idle, _), (.closing, .display), (.asking, _):
            break
        case (.closing, .elsewhere), (.named, _):
            state = .idle
        }
    }

    /// `bound` passed since the ask and no landing answered it: the request ends, as a landing would end it.
    public mutating func expired() {
        if asking { state = .idle }
    }

    /// Something covers the display, VoiceOver went off, or the run ended: nothing is asked or held.
    public mutating func ended() {
        state = .idle
        pageOpening = false
    }
}
