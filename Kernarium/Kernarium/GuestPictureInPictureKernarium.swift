// SPDX-License-Identifier: GPL-2.0-or-later

extension GuestPictureInPicture {
    /// Kernarium's window. Its playback session mixes with other audio, so
    /// that a guest's sound does not stop what the user plays beside it.
    static let shared = GuestPictureInPicture(
        configuration: Configuration(
            logPrefix: "Kernarium: ",
            mixesWithOthers: true
        )
    )

    /// The policy told when the window starts, fails and stops.
    var controller: BackgroundController? {
        get { events as? BackgroundController }
        set { events = newValue }
    }
}
