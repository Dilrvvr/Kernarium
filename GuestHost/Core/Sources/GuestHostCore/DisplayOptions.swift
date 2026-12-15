// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The display option set on Home, kept across launches. The guest's display
/// always follows the window, so that is not an option; a value an earlier
/// version stored for it is ignored.
///
/// The resolution (`ResolutionChoices`) follows the device until the person
/// sets it: the choice nearest 1.5 (240 dpi) where the system holds the
/// application's memory to `lowMemoryAtMostBytes` or less, and the choice
/// nearest 2.0 (320 dpi) elsewhere, native where that is the nearest. A choice
/// made on Home is kept as made and the default never replaces it. Native is
/// stored as the symbol and not as the screen's number, which differs between
/// devices and display zooms.
public struct DisplayOptions: Codable, Equatable, Sendable {
    /// What the person chose for the resolution; nil until they choose.
    public var chosenScale: GuestDisplayScale?

    public init(chosenScale: GuestDisplayScale? = nil) {
        self.chosenScale = chosenScale
    }

    /// A device whose memory limit is this much (4 GiB) or less is a
    /// low-memory device, whose default resolution is lower.
    public static let lowMemoryAtMostBytes: UInt64 = 4 << 30

    /// Whether `memoryLimitBytes`, what the system holds the application's
    /// memory to (`MemoryLimit.bytes`), is a low-memory device's. Zero is no
    /// limit, a Mac, which has more than the threshold.
    public static func isLowMemory(_ memoryLimitBytes: UInt64) -> Bool {
        memoryLimitBytes != 0 && memoryLimitBytes <= lowMemoryAtMostBytes
    }

    /// The default for `memoryLimitBytes`: the choice nearest 1.5 on a
    /// low-memory device and the one nearest 2.0 elsewhere. It is `.native`
    /// where that is the choice nearest: a screen whose native scale is 2.0, or
    /// one with no choice that near.
    public static func defaultScale(memoryLimitBytes: UInt64, choices: ResolutionChoices) -> GuestDisplayScale {
        let wanted = isLowMemory(memoryLimitBytes)
            ? ResolutionChoices.lowMemoryDefault : ResolutionChoices.highMemoryDefault
        return choices.scale(at: choices.index(nearest: .factor(wanted)))
    }

    /// The resolution as the guest draws: the person's choice, else the
    /// default, either as a choice of `choices`.
    public func scale(memoryLimitBytes: UInt64, choices: ResolutionChoices) -> GuestDisplayScale {
        choices.resolve(
            chosenScale ?? Self.defaultScale(memoryLimitBytes: memoryLimitBytes, choices: choices))
    }

    // The stored form keeps `scale`, which the Resolution control writes. The
    // forms before it kept Retina mode as `retina`, and from the default on as
    // `chosen` too; whatever they hold is no choice, so the person who comes
    // from them gets today's default (once, since a choice made afterwards is
    // stored as `scale`).
    private enum CodingKeys: String, CodingKey { case scale }

    public init(from decoder: any Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        // A value that is no scale is no choice.
        chosenScale = try? values.decode(GuestDisplayScale.self, forKey: .scale)
    }

    public func encode(to encoder: any Encoder) throws {
        var values = encoder.container(keyedBy: CodingKeys.self)
        try values.encodeIfPresent(chosenScale, forKey: .scale)
    }
}
