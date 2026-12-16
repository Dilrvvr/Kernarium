// SPDX-License-Identifier: GPL-2.0-or-later

/// Where VoiceOver's focus goes as Settings closes over the key bar: back to the bar's Settings key, which
/// the person pressed to open it. The system hands a sheet's presenter its own focus as the sheet goes, which
/// lands on Android's screen, so the bar is asked for the key once the sheet is gone, and asked again each
/// time VoiceOver's own notice of a landing says the display. Every step follows a landing or the sheet:
/// nothing here waits for a time.
///
/// - `closing`: Settings' sheet starts to go. The display does not take VoiceOver's focus meanwhile
///   (`keeps`), and the landing the system makes as the sheet goes is waited out.
/// - `closed`: the sheet is gone; the bar is asked for the key.
/// - A landing on the display means the system's focus came after the request: the bar is asked again, up to
///   `asks` times in all.
/// - A landing anywhere else, the key itself or where the person went, ends the request and the hold on the
///   display, and nothing is asked again. The person's own move is never answered.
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
        /// Asked this many times, and no landing has ended it.
        case asking(Int)
    }

    /// How many times the bar is asked for one close, the first included.
    public static let asks = 3

    public private(set) var state = State.idle

    public init() {}

    /// The display stays out of VoiceOver's focus: a request is under way.
    public var keeps: Bool { state != .idle }

    /// The sheet starts to go. `canAsk` is false where something else has the focus to give (a card, an
    /// alert, a busy screen, another sheet, a pause for space, the run's sentence still being spoken), or the
    /// bar is not there, or VoiceOver is not running.
    public mutating func closing(canAsk: Bool) {
        state = canAsk ? .closing : .idle
    }

    /// The sheet is gone. `canAsk` is asked again, as the sheet's going may have let something take its place.
    public mutating func closed(canAsk: Bool) -> Step? {
        guard state == .closing else { return nil }
        guard canAsk else {
            state = .idle
            return nil
        }
        state = .asking(1)
        return .ask
    }

    /// VoiceOver reports where its focus landed.
    public mutating func landed(_ landing: Landing) -> Step? {
        switch (state, landing) {
        case (.idle, _), (.closing, .display):
            return nil
        case (.closing, .elsewhere), (.asking, .elsewhere):
            state = .idle
            return nil
        case (.asking(let asked), .display):
            guard asked < Self.asks else {
                state = .idle
                return nil
            }
            state = .asking(asked + 1)
            return .ask
        }
    }

    /// Something covers the display, VoiceOver went off, or the run ended: nothing is asked or held.
    public mutating func ended() {
        state = .idle
    }
}
