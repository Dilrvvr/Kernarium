// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What Android does when Andarium leaves the foreground, one choice per guest
/// (`Guest.background`), read at each background edge.
public enum BackgroundMode: String, CaseIterable, Codable, Sendable {
    /// Android pauses and carries on at the return.
    case pause
    /// Android keeps running while one of its apps plays media with sound
    /// reaching the output (`MediaRule`); everything else pauses.
    case media
    /// Android keeps running in a small window over other apps.
    case pictureInPicture

    /// The mode of a guest that has not chosen one: also of a guest stored
    /// before the choice existed, and of a stored value that is not one of the
    /// three (`Guest.init(from:)`).
    public static let `default` = BackgroundMode.media

    /// Whether Now Playing and the remote commands follow Android's media in
    /// this mode. Pause shows none, so that a guest that pauses at the edge
    /// leaves no card that cannot be played.
    public var passesMediaThrough: Bool { self != .pause }
}
