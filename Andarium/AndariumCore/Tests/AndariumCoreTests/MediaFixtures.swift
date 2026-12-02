// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
@testable import AndariumCore

/// A session of local music that plays, and the states the tests turn it into.
func musicSession(
    package: String = "com.example.music", state: Int = AndroidPlayback.playing, usage: Int = 1,
    playbackType: Int = MediaSession.localPlayback, actions: MediaActions = [.play, .pause, .skipToNext, .skipToPrevious],
    title: String = "Tone", artist: String = "Probe", album: String = "Album", positionMs: Int64 = 1_000,
    updatedMs: Int64 = 0, speed: Double = 1, durationMs: Int64 = -1, artworkID: UInt32? = nil,
    source: MediaSession.Source = .dump, frame: UInt32? = nil
) -> MediaSession {
    MediaSession(
        package: package, state: state, positionMs: positionMs, speed: speed, updatedMs: updatedMs,
        actions: actions, usage: usage, playbackType: playbackType, title: title, artist: artist, album: album,
        durationMs: durationMs, artworkID: artworkID, source: source, frame: frame)
}

/// A state whose session was read at `at` (when Android's clock read
/// `uptimeMs`), with the output running since then.
func mediaState(
    _ session: MediaSession?, uptimeMs: Int64? = nil, sounding: Bool = true, at now: Double = 100
) -> MediaState {
    var state = MediaState()
    state.update(session: session, uptimeMs: uptimeMs, at: now)
    if sounding { state.apply(.outputStarted, at: now) }
    return state
}

extension PauseController {
    /// A frame the reader read of the guest run now under way: what a test
    /// that does not care which run a frame is of delivers.
    func mediaSessionDidChange(_ session: MediaSession?, uptimeMs: Int64? = nil) {
        mediaSessionDidChange(session, uptimeMs: uptimeMs, guestRun: guestRun)
    }
}
