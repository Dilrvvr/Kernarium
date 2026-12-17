// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The rules by which Andarium learns how Android has turned its screen: one events stream for a run, one read of
/// the display's rotation at its start and for each line that asks, a bounded wait before a lost stream is opened
/// again, and no polling. The runtime does what the watch asks and tells it what came of it; the watch holds no
/// clock, no connection and no task, so every rule is a plain test.
public struct AndroidTurnWatch: Equatable, Sendable {
    /// What the run asks of the watch.
    public enum Wish: Equatable, Sendable {
        /// No run to watch (none, Android starting or restarting, recovery, a host that turns the interface): the
        /// views are upright.
        case off
        /// A run whose guest cannot be asked now (held, asleep, the application in the background): no stream, and
        /// the views keep their turn until the guest is back and has been read.
        case paused
        /// Android is up and can be asked.
        case on
    }

    /// What a run wants of the watch, from what it knows of itself: nothing outside a normal run, before Android is
    /// up, while it goes down and where the host turns the guest itself; the stream closed while the application is
    /// in the background or the guest cannot be asked (`PauseController.guestCanBeAsked`: a guest kept for media can
    /// be, in the background); the stream and the reads otherwise.
    public static func wanted(
        normalRun: Bool, androidIsUp: Bool, androidIsGoingDown: Bool, hostTurnsGuest: Bool, inBackground: Bool,
        guestCanBeAsked: Bool
    ) -> Wish {
        guard normalRun, androidIsUp, !androidIsGoingDown, !hostTurnsGuest else { return .off }
        return inBackground || !guestCanBeAsked ? .paused : .on
    }

    public enum Input: Equatable, Sendable {
        case wish(Wish)
        /// adbd took the stream's command.
        case streamOpened
        /// A line of the stream that asks for a read (`AndroidTurnEvents.asksForRead`).
        case line
        /// The stream ended or could not be opened; `lived` is how long it had been open, zero if it never was.
        case streamEnded(lived: Duration)
        /// A read ended with the display's rotation as the guest said it, or nil where it said nothing usable.
        case readFinished(quarterTurns: Int?)
        /// The wait the watch asked for is over.
        case timerFired
    }

    public enum Effect: Equatable, Sendable {
        case openStream
        case closeStream
        /// Read the display's rotation once.
        case read
        /// Replaces any timer already running.
        case startTimer(Duration)
        case cancelTimer
    }

    /// The waits before a lost stream is opened again, and before a read that failed is made again. After the last
    /// one the watch waits for the next lifecycle event (a `.wish(.on)` while it is already on).
    public static let backoff: [Duration] = [.seconds(1), .seconds(2), .seconds(4), .seconds(8)]

    /// A stream that was open this long was a working one: the failures before it are forgotten.
    public static let stableAfter = Duration.seconds(30)

    /// The display's rotation as last read.
    public private(set) var turn = AndroidTurn.upright

    private enum StreamState: Equatable, Sendable {
        case closed, opening, open, backingOff, gaveUp
    }

    private enum TimerPurpose: Equatable, Sendable {
        case reopen, retryRead
    }

    private var wish = Wish.off
    private var stream = StreamState.closed
    private var timer: TimerPurpose?
    private var reading = false
    private var readAgain = false
    private var streamFailures = 0
    private var readFailures = 0

    public init() {}

    public mutating func handle(_ input: Input) -> [Effect] {
        switch input {
        case .wish(let wish): return handle(wish)
        case .streamOpened:
            guard wish == .on, stream == .opening else { return [] }
            stream = .open
            return requestRead()
        case .line:
            guard wish == .on, stream == .open else { return [] }
            return requestRead()
        case .streamEnded(let lived):
            guard wish == .on, stream == .opening || stream == .open else { return [] }
            if lived >= Self.stableAfter { streamFailures = 0 }
            stream = .closed
            guard streamFailures < Self.backoff.count else {
                // The wait is over and so is the watch's own part: the next lifecycle event begins it again. Nothing
                // tells the turn meanwhile, so the views are upright, as they are for a run that is not watched.
                stream = .gaveUp
                turn = .upright
                // A read still out is no answer to anything now: it must not turn the views again, nor start another.
                reading = false
                readAgain = false
                defer { timer = nil }
                return timer == nil ? [] : [.cancelTimer]
            }
            let delay = Self.backoff[streamFailures]
            streamFailures += 1
            stream = .backingOff
            timer = .reopen
            return [.startTimer(delay)]
        case .readFinished(let quarterTurns):
            guard reading else { return [] }
            reading = false
            if let turned = quarterTurns.flatMap(AndroidTurn.init(quarterTurns:)) {
                turn = turned
                readFailures = 0
            } else if !readAgain, stream == .open, readFailures < Self.backoff.count {
                // A read that says nothing keeps the turn as it was, and is tried again a few times.
                let delay = Self.backoff[readFailures]
                readFailures += 1
                timer = .retryRead
                return [.startTimer(delay)]
            }
            return readAgain ? requestRead() : []
        case .timerFired:
            guard let purpose = timer else { return [] }
            timer = nil
            switch purpose {
            case .reopen:
                guard wish == .on, stream == .backingOff else { return [] }
                stream = .opening
                return [.openStream]
            case .retryRead:
                guard wish == .on, stream == .open else { return [] }
                return requestRead()
            }
        }
    }

    private mutating func handle(_ new: Wish) -> [Effect] {
        switch new {
        case .on:
            switch wish {
            case .on:
                // The lifecycle says the guest can be asked again: a watch that gave up begins again.
                guard stream == .gaveUp else { return [] }
            case .off, .paused:
                break
            }
            wish = .on
            streamFailures = 0
            readFailures = 0
            stream = .opening
            return [.openStream]
        case .paused, .off:
            let hadStream = stream == .opening || stream == .open
            let hadTimer = timer != nil
            wish = new
            if new == .off { turn = .upright }
            stream = .closed
            timer = nil
            reading = false
            readAgain = false
            var effects: [Effect] = []
            if hadStream { effects.append(.closeStream) }
            if hadTimer { effects.append(.cancelTimer) }
            return effects
        }
    }

    /// One read now, or one more after the one under way: a burst of lines is at most one read more.
    private mutating func requestRead() -> [Effect] {
        if reading {
            readAgain = true
            return []
        }
        readAgain = false
        reading = true
        // A read that was waiting to be tried again is this one.
        if timer == .retryRead {
            timer = nil
            return [.cancelTimer, .read]
        }
        return [.read]
    }
}
