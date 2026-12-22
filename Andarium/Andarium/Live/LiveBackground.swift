// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_BACKGROUND_MODES

import AndariumCore
import Foundation
import UIKit

/// What keeps the guest running behind the edge for something of its own: the
/// Picture in Picture window of the mode of that name. It tells the policy what
/// the window does (`PauseController`) and the runtime what the policy asks of
/// it; the policy decides what the guest does meanwhile.
@MainActor
final class LiveBackground: PictureInPictureEvents {
    /// The window's playback session does not mix with other audio, so that the
    /// application is the Now Playing app while it shows the window.
    let window = GuestPictureInPicture(
        configuration: GuestPictureInPicture.Configuration(logPrefix: "Andarium: ", mixesWithOthers: false))
    /// The policy told what the window does.
    weak var pause: PauseController?

    init() {
        window.events = self
    }

    /// What the system says of the window, read at an edge and where the
    /// application is active again.
    var windowState: BackgroundWindowState {
        if window.isActive { return .active }
        return window.canStart ? .possible : .none
    }

    // MARK: The run

    func guestStarted() {
        window.guestRunningChanged(true)
    }

    /// The run is over: a window of it has nothing left to keep.
    func guestEnded() {
        window.guestRunningChanged(false)
    }

    /// The mode in force changed: the window is wanted, or not, from now on.
    func modeChanged() {
        window.refresh()
    }

    /// A guest paused for space is shown in no window.
    func spacePauseChanged() {
        window.refresh()
    }

    // MARK: What the window tells the policy

    /// A window iOS shows after the policy paused the guest behind the edge
    /// (it did not show in time) is not taken, and the window closes.
    @discardableResult
    func pictureInPictureDidStart() -> Bool {
        pause?.windowDidStart()
        return pause?.phase != .paused
    }
    func pictureInPictureDidFailToStart() { pause?.windowDidFailToStart() }
    func pictureInPictureDidStop() { pause?.windowDidStop() }
}

extension LiveRuntime {
    /// Whether the guest of this run is to be shown in the window: it chose
    /// Picture in Picture, and the guest is running and not paused for space.
    var windowWanted: Bool {
        runActive && !pause.isPausedForSpace && effectiveBackgroundMode == .pictureInPicture
    }

    /// The person chose another mode while the guest runs (Settings has Home's
    /// row). The window is armed for Picture in Picture or let go of, the
    /// policy lets go of a keep the new mode does not name, and the Now Playing
    /// card follows the mode; the leave after reads the new one.
    func backgroundModeChanged() {
        guard runActive else { return }
        background.modeChanged()
        pause.backgroundModeChanged()
        updateNowPlaying()
    }
}

#else

import AndariumCore
import Foundation

/// A build without background modes (`NO_BACKGROUND_MODES`) has no Picture in
/// Picture window and keeps no guest behind the edge: the runtime still tells
/// this what the run does, and it does nothing with it.
@MainActor
final class LiveBackground {
    weak var pause: PauseController?
    var windowState: BackgroundWindowState { .none }
    func guestStarted() {}
    func guestEnded() {}
    func spacePauseChanged() {}
}

#endif
