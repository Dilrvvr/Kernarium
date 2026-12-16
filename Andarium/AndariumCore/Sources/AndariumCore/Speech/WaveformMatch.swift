// SPDX-License-Identifier: GPL-2.0-or-later

import Accelerate
import Foundation

/// Whether two renders of one phrase are one voice's waveform, up to the level the volume stage sets and to how
/// far the two are out of step.
///
/// The speech synthesizer's render with the assistive settings on and its plain render of the voice that those
/// settings chose are the same samples, with two differences that follow from the volume stage: the level (VoiceOver's
/// volume scales it, at 5 % to about -44 dB), and the render arrives as whole blocks of `block` frames, cut short
/// at the end and out of step with the plain one by a lead or a lag that was 91 frames (4 ms at 22.05 kHz) on a phone and
/// may be any part of a block. The correlation is taken at every shift up to a block, so that however the two are
/// out of step the same waveform is found, and nothing else reaches `threshold`.
public enum WaveformMatch {
    /// The frames in one block of the volume stage's render.
    public static let block = 1024
    /// The largest shift between two renders of one voice, in frames: one block.
    public static let maxLag = block
    /// How far two renders of one voice may differ in length, in frames: the whole shift between them and the part
    /// of a block that the end of the render is cut short by (a render ends on a block boundary, so the cut is up to
    /// a block less one frame, and it adds to a lead that is up to a block).
    public static let lengthSlack = maxLag + block
    /// The correlation that two renders of one voice reach and two voices do not.
    public static let threshold = 0.999

    /// Whether `other` is `reference` at another level, up to `maxLag` frames out of step and cut short at the end.
    public static func matches(_ reference: [Float], _ other: [Float]) -> Bool {
        guard !reference.isEmpty, !other.isEmpty, abs(reference.count - other.count) <= lengthSlack else {
            return false
        }
        return bestCorrelation(reference, other) >= threshold
    }

    /// The largest normalized correlation of `reference[i]` with `other[i + lag]` for a `lag` from `-maxLag` to
    /// `maxLag`, over the frames both have: 0 where no shift leaves the two more than half of the shorter in
    /// common, or where the frames they have in common are silent. One dot product for each shift, in vDSP.
    public static func bestCorrelation(_ reference: [Float], _ other: [Float]) -> Double {
        let shorter = min(reference.count, other.count)
        guard shorter > 0 else { return 0 }
        let referenceEnergy = runningEnergy(reference)
        let otherEnergy = runningEnergy(other)
        var best = 0.0
        reference.withUnsafeBufferPointer { a in
            other.withUnsafeBufferPointer { b in
                for lag in -maxLag...maxLag {
                    let first = max(0, -lag)
                    let end = min(a.count, b.count - lag)
                    guard end - first >= shorter / 2 else { continue }
                    let left = referenceEnergy[end] - referenceEnergy[first]
                    let right = otherEnergy[end + lag] - otherEnergy[first + lag]
                    guard left > 0, right > 0 else { continue }
                    var cross: Float = 0
                    vDSP_dotpr(
                        a.baseAddress! + first, 1, b.baseAddress! + first + lag, 1, &cross,
                        vDSP_Length(end - first))
                    best = max(best, Double(cross) / (left * right).squareRoot())
                }
            }
        }
        return best
    }

    /// `energy[n]` is the sum of the squares of the first `n` frames, so that the energy of any stretch is a
    /// difference of two entries.
    private static func runningEnergy(_ samples: [Float]) -> [Double] {
        var energy = [Double](repeating: 0, count: samples.count + 1)
        var sum = 0.0
        for (index, sample) in samples.enumerated() {
            sum += Double(sample) * Double(sample)
            energy[index + 1] = sum
        }
        return energy
    }
}
