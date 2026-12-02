// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Whether the host passes Android's media through to iOS (Now Playing, the
/// remote commands, and keeping Android running for the media): only on an
/// image that carries the media reader tool, and only through a client the
/// application has for that tool's protocol. There is no reduced version for
/// an image without the tool: it offers no passthrough at all, and its guest
/// pauses as it always has.
public enum MediaPassthrough {
    /// The media bridge protocol versions this build's client speaks
    /// (`MediaBridgeClient`). An image whose tool speaks one of them is passed
    /// through (`isOffered`, `BackgroundModeOffer`); an image whose tool speaks
    /// another, and one without the tool, is not.
    public static let clientVersions: ClosedRange<Int>? = MediaBridgeProtocol.versions

    /// Whether an image whose manifest records `imageBridge` is passed through
    /// by a client that speaks `clientVersions`.
    public static func isOffered(
        imageBridge: Int?, clientVersions: ClosedRange<Int>? = MediaPassthrough.clientVersions
    ) -> Bool {
        guard let imageBridge, let clientVersions else { return false }
        return clientVersions.contains(imageBridge)
    }

    /// `isOffered` for the system a guest runs.
    public static func isOffered(system: SystemInfo) -> Bool {
        isOffered(imageBridge: system.mediaBridge)
    }
}

/// The background modes Home offers for a guest, in the order its menu lists
/// them, and the mode that is in force for the one the guest stores. A mode is
/// offered only where it works: Pause everywhere, Keep media playing where the
/// image's media is passed through (`MediaPassthrough`), Picture in Picture
/// where the device supports it, whatever the image. Both are offered unless
/// the launch turns them off (`BackgroundModeAvailability`, a test's setting):
/// then the offer is Pause alone, so that every guest's mode in force is Pause
/// whatever it stores, and there is no choice to show.
public struct BackgroundModeOffer: Equatable, Sendable {
    public private(set) var modes: [BackgroundMode]

    public init(
        mediaPassthrough: Bool, pictureInPicture: Bool = false,
        availability: BackgroundModeAvailability = .on
    ) {
        modes = [.pause]
        guard availability.isOn else { return }
        if mediaPassthrough { modes.append(.media) }
        if pictureInPicture { modes.append(.pictureInPicture) }
    }

    public init(
        system: SystemInfo, pictureInPicture: Bool = false,
        availability: BackgroundModeAvailability = .on
    ) {
        self.init(
            mediaPassthrough: MediaPassthrough.isOffered(system: system), pictureInPicture: pictureInPicture,
            availability: availability)
    }

    /// Whether the person has anything to choose: Home shows the row only
    /// then, since a menu of one choice decides nothing.
    public var isChoice: Bool { modes.count > 1 }

    /// The mode in force for the one the guest stores: the stored one where it
    /// works, Pause where it does not. The stored choice is kept as it is, so
    /// that an image that offers it brings it back.
    public func effective(_ stored: BackgroundMode) -> BackgroundMode {
        modes.contains(stored) ? stored : .pause
    }
}
