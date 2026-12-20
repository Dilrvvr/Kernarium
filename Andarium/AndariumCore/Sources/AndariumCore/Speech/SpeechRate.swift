// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public struct SpeechRate: Equatable, Sendable {
    public static let speedCap = 4.02
    private static let rates: [(apple: Double, multiplier: Double)] = [
        (0, 0.56), (0.4, 0.91), (0.5, 1), (0.6, 1.59),
        (0.7, 2.11), (0.8, 2.82), (0.9, 3.52), (1, 4.02),
    ]

    public let apple: Float
    public let timePitch: Double
    public let pitch: Float

    public init(rate: UInt16, pitch: UInt16, speedCap: Double = Self.speedCap) {
        let multiplier = Double(min(600, max(10, rate))) / 100
        self.pitch = min(2, max(0.5, Float(pitch) / 100))
        if multiplier < 0.56 {
            apple = 0
            timePitch = multiplier / 0.56
        } else if multiplier > 4.02 {
            apple = 1
            timePitch = min(multiplier, max(4.02, speedCap)) / 4.02
        } else {
            let index = Self.rates.firstIndex { $0.multiplier >= multiplier } ?? Self.rates.count - 1
            let upper = Self.rates[index]
            let lower = Self.rates[max(0, index - 1)]
            apple = index == 0 ? 0 : Float(lower.apple + (upper.apple - lower.apple)
                * (multiplier - lower.multiplier) / (upper.multiplier - lower.multiplier))
            timePitch = 1
        }
    }

    /// The rate for an utterance that asks for the assistive-technology settings. VoiceOver replaces a request
    /// for exactly Apple's default rate (0.5) with its own speaking rate; the next float below it is not replaced
    /// and sounds the same.
    public var appleKeepingRate: Float { apple == 0.5 ? apple.nextDown : apple }

    /// The offset is in bytes of source PCM, before conversion and time stretching.
    public func markerSample(
        byteOffset: Int, bufferBase: Int, bytesPerFrame: Int, sampleRate: Double
    ) -> UInt32? {
        guard byteOffset >= 0, bufferBase >= 0, bytesPerFrame > 0, sampleRate > 0 else { return nil }
        let source = Double(bufferBase) + Double(byteOffset / bytesPerFrame)
        return UInt32(exactly: (source * 22_050 / sampleRate / timePitch).rounded())
    }
}
