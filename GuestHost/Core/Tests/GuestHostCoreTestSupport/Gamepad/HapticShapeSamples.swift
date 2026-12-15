// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore

/// The HAL's timing contract (`getPrimitiveDuration`, `perform`) and sample
/// levels for checking both the shape model and the host's pattern conversion.
public enum HapticShapeSamples {
    public static let primitiveDurations: [HapticPrimitive: UInt32] = [
        .noop: 0, .click: 12, .thud: 60, .spin: 140, .quickRise: 120, .slowRise: 400, .quickFall: 80,
        .lightTick: 8, .lowTick: 12,
    ]
    public static let effectDurations: [HapticEffect: UInt32] = [
        .click: 12, .doubleClick: 112, .tick: 8, .thud: 60, .pop: 12, .heavyClick: 16, .textureTick: 8,
    ]

    public static func everyElement() -> [HapticEvent] {
        var events: [HapticEvent] = []
        for (primitive, duration) in primitiveDurations {
            for scale in [Float(0), 0.01, 0.5, 1] {
                events.append(.primitive(primitive, scale: scale, durationMilliseconds: duration))
            }
        }
        for (effect, duration) in effectDurations {
            for strength in HapticStrength.allCases { events.append(.effect(effect, strength: strength, durationMilliseconds: duration)) }
        }
        for duration: UInt32 in [1, 10, 500, 29_999, 30_000, 31_000, UInt32.max] {
            for intensity in [Float(0.01), 0.5, 1] {
                for sharpness in [Float(0), 0.5, 1] {
                    events.append(.tone(durationMilliseconds: duration, intensity: intensity, sharpness: sharpness))
                }
            }
        }
        return events
    }
}
