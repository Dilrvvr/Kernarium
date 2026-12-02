// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the host knows of the tool's session from the frames of one stream,
/// and when it lets the policy know. It has no clock of its own: every call is
/// given the time, so a test moves time by hand.
///
/// - The host applies at most four NOW a second and keeps the newest of those
///   that arrive faster: a frame carries the whole state, so a dropped one
///   leaves nothing wrong. A NOW older than the newest the host saw (the
///   serial counts from 0 and wraps at 2^32) is dropped.
/// - It holds the last picture it took, bound to the session of the NOW that
///   names it: an ARTWORK comes right before the NOW that names it, so the
///   next NOW to arrive either names the picture (the picture is then that
///   session's package's) or does not (the picture is dropped). A picture is
///   never shown for another package than the one it came with, and it goes
///   when the session changes or ends. The tool's picture id is a 32-bit value
///   derived from content, so two pictures can share one: the id only matches
///   a NOW to the ARTWORK before it, and everything the host hands on is keyed
///   on the host's own token of the frame it received (`MediaSession.artworkID`
///   is that token, a new one for every picture taken, never the tool's id).
/// - A picture the host refused takes the held one away: the icon stands for
///   the 60 s that the decoder takes no picture.
public struct MediaBridgeModel: Sendable {
    public enum Action: Equatable, Sendable {
        case none
        /// What `reading` returns has changed.
        case changed
        /// A NOW waits for its turn: ask `release` at this time (seconds on
        /// the stream's clock).
        case hold(until: Double)
    }

    /// What the stream has said of the session: nothing yet, or the session
    /// (nil: none qualifies).
    private enum Known: Sendable {
        case nothing
        case session(MediaSession?)
    }

    private var known = Known.nothing
    private var pending: MediaBridgeNow?
    private var lastAppliedAt = -Double.infinity
    private var newestSerial: UInt32?
    /// The picture of the last ARTWORK taken, with the host's token for that
    /// frame and the package of the session whose NOW named it (nil until the
    /// next NOW has).
    private struct Held: Sendable {
        var token: UInt32
        var art: MediaBridgeArtwork
        var package: String?
    }

    private var picture: Held?
    /// The token of the last picture taken.
    public private(set) var lastToken: UInt32 = 0
    /// The token of the last frame applied (`MediaSession.frame`).
    public private(set) var lastFrame: UInt32 = 0
    /// The package of the session that is shown, for the commands that name it.
    public private(set) var shownPackage: String?

    /// `tokensAfter` and `framesAfter` are the last picture and frame tokens
    /// of an earlier stream of the same run: a token is never given twice
    /// while an image, a card or the policy's position may hold one.
    public init(tokensAfter last: UInt32 = 0, framesAfter lastFrame: UInt32 = 0) {
        lastToken = last
        self.lastFrame = lastFrame
    }

    /// Whether the tool has said anything of the session yet.
    public var hasReading: Bool {
        if case .session = known { return true }
        return false
    }

    /// What the media policy reads: what the tool said, or that the host does
    /// not know yet (a stream that has said nothing, which leaves what the host
    /// knew as it was).
    public var reading: MediaReading {
        switch known {
        case .nothing: MediaReading(outcome: .unreadable)
        case .session(let session): MediaReading(outcome: .session(session))
        }
    }

    /// The picture the shown session names, or nil. `id` is the token the
    /// session carries (`MediaSession.artworkID`), not the tool's picture id.
    public func artwork(id: UInt32) -> MediaBridgeArtwork? {
        // Only a picture a NOW has claimed for the package that is shown: one
        // still waiting for its NOW, or bound to another package, is nobody's.
        guard id != 0, let picture, picture.token == id, let package = picture.package,
              package == shownPackage
        else { return nil }
        return picture.art
    }

    /// Takes what a frame said at `now`.
    public mutating func receive(_ event: MediaBridgeEvent, at now: Double) -> Action {
        switch event {
        case .now(let frame):
            if let newest = newestSerial, Self.isOlder(frame.serial, than: newest) {
                // Dropped, but it is the NOW the picture before it was sent for:
                // it consumes that claim, so that no later NOW takes the picture
                // by naming the same wire id.
                if picture?.package == nil { picture = nil }
                return .none
            }
            newestSerial = frame.serial
            // The picture's life follows the frames in the order they arrive,
            // while what is shown follows the applied ones: a held end, a held
            // NOW that another replaces, cannot revive or delete a picture.
            bindPicture(to: frame)
            endPicture(for: frame)
            if now - lastAppliedAt >= MediaBridgeProtocol.nowApplyInterval {
                apply(frame, at: now)
                return .changed
            }
            pending = frame
            return .hold(until: lastAppliedAt + MediaBridgeProtocol.nowApplyInterval)
        case .artwork(let art):
            lastToken &+= 1
            if lastToken == 0 { lastToken = 1 }
            picture = Held(token: lastToken, art: art, package: nil)
            return .none
        case .artworkRefused:
            picture = nil
            return clearShownArtwork()
        case .hello, .result, .skipped:
            return .none
        }
    }

    /// The picture the shown session names is gone: the session names none,
    /// and the card is told, so that it draws the application's icon without
    /// waiting for the next NOW.
    private mutating func clearShownArtwork() -> Action {
        guard case .session(var session?) = known, session.artworkID != nil else { return .none }
        session.artworkID = nil
        known = .session(session)
        return .changed
    }

    /// The time a held NOW was waiting for has come.
    public mutating func release(at now: Double) -> Action {
        guard let frame = pending else { return .none }
        let due = lastAppliedAt + MediaBridgeProtocol.nowApplyInterval
        guard now >= due else { return .hold(until: due) }
        apply(frame, at: now)
        return .changed
    }

    /// The NOW that comes after a picture settles whose it is: it names the
    /// picture and the picture is of its session's package, or the picture
    /// was not for anything the host shows and goes. This runs when the frame
    /// arrives, not when it is applied, so a NOW that waits for its turn
    /// cannot take a picture that was sent for the one after it.
    private mutating func bindPicture(to frame: MediaBridgeNow) {
        guard let held = picture, held.package == nil else { return }
        if let playing = frame.session, playing.artworkID != 0, playing.artworkID == held.art.id {
            picture?.package = playing.package
        } else {
            picture = nil
        }
    }

    /// The session the frame says is another than the one the picture is bound
    /// to, or none: the picture goes at that point of the stream, whenever
    /// the frame is applied.
    private mutating func endPicture(for frame: MediaBridgeNow) {
        guard let held = picture, let package = held.package else { return }
        if frame.session?.package != package { picture = nil }
    }

    private mutating func apply(_ frame: MediaBridgeNow, at now: Double) {
        pending = nil
        lastAppliedAt = now
        guard let playing = frame.session else {
            known = .session(nil)
            shownPackage = nil
            return
        }
        // A picture is shown for the package it is bound to and the id the
        // frame names; the picture itself came and went in arrival order.
        let named: UInt32?
        if let held = picture, playing.artworkID != 0, held.art.id == playing.artworkID,
           held.package == playing.package {
            named = held.token
        } else {
            named = nil
        }
        shownPackage = playing.package
        lastFrame &+= 1
        if lastFrame == 0 { lastFrame = 1 }
        known = .session(MediaSession(
            package: playing.package, state: playing.state, positionMs: playing.positionMs,
            speed: Double(playing.speed), updatedMs: 0, actions: MediaActions(rawValue: playing.actions),
            usage: playing.usage, playbackType: playing.playbackType, title: playing.title,
            artist: playing.artist, album: playing.album, durationMs: playing.durationMs, artworkID: named,
            source: .bridge, frame: lastFrame))
    }

    /// Whether serial `a` is older than `b` on a counter that wraps at 2^32: it
    /// is behind by less than half the range.
    static func isOlder(_ a: UInt32, than b: UInt32) -> Bool {
        let behind = b &- a
        return behind != 0 && behind < 0x8000_0000
    }
}

/// When the host starts the tool again after a stream ended, as a pure value.
/// A tool that dies at once must not spin the host: each end that was not a
/// healthy run doubles the wait (1 s, 2 s, 4 s ... at most 60 s), a stream that
/// broke the protocol waits at least 10 s, and after eight in a row the host
/// stops asking until the run begins again (`reset`).
public struct MediaBridgeRestartPolicy: Equatable, Sendable {
    /// A stream that said HELLO and ran this long (seconds) was a healthy one,
    /// whatever ended it: a guest suspend ends every stream.
    public static let healthyAfter = 10.0
    public static let longestWait = 60.0
    public static let violationWait = 10.0
    public static let giveUpAfter = 8

    public private(set) var failures = 0
    /// The stream clock's time before which no stream starts.
    public private(set) var notBefore = 0.0

    public init() {}

    public var givenUp: Bool { failures >= Self.giveUpAfter }

    /// Whether a stream may start at `now`.
    public func mayStart(at now: Double) -> Bool { !givenUp && now >= notBefore }

    /// The seconds from `now` until the next start is allowed.
    public func wait(at now: Double) -> Double { max(notBefore - now, 0) }

    /// A stream ended at `now` after `ran` seconds from its HELLO (nil: no
    /// HELLO came). `violated` says it broke the protocol.
    public mutating func ended(at now: Double, ran: Double?, violated: Bool) {
        if let ran, ran >= Self.healthyAfter, !violated {
            failures = 0
            notBefore = now
            return
        }
        failures += 1
        var wait = min(pow(2, Double(failures - 1)), Self.longestWait)
        if violated { wait = max(wait, Self.violationWait) }
        notBefore = now + wait
    }

    /// A new run: nothing of the last carries over.
    public mutating func reset() { self = MediaBridgeRestartPolicy() }
}
