// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

// How the voice follower tells two renders of one voice from two voices (`WaveformMatch`): up to the level the
// volume stage sets, and at any shift up to one block of frames. The signals are noise, which two different
// voices (and two shifts of one) share nothing of, so that a match is the waveform and nothing else.
struct WaveformMatchTests {
    /// Noise in [-0.5, 0.5), the same for the same seed.
    private static func noise(_ seed: UInt32, count: Int = 6000) -> [Float] {
        var state = seed
        return (0..<count).map { _ in
            state = state &* 1_664_525 &+ 1_013_904_223
            return Float(state >> 8) / Float(1 << 24) - 0.5
        }
    }

    private static func rmsDecibels(_ samples: [Float]) -> Double {
        let energy = samples.reduce(0.0) { $0 + Double($1) * Double($1) }
        return 20 * log10((energy / Double(samples.count)).squareRoot())
    }

    /// `samples` scaled so that its level is `decibels` (rms, full scale 1), and rounded to 16-bit steps, as the
    /// render of a quiet voice arrives.
    private static func quiet(_ samples: [Float], at decibels: Double) -> [Float] {
        let scale = Float(pow(10, decibels / 20) / pow(10, rmsDecibels(samples) / 20))
        return samples.map { ($0 * scale * 32_768).rounded() / 32_768 }
    }

    @Test func theSameWaveformMatchesAtAnyLevelAndNothingElseDoes() {
        let wave = Self.noise(1)
        #expect(WaveformMatch.matches(wave, wave))
        #expect(WaveformMatch.matches(wave, wave.map { $0 * 0.05 }))
        #expect(WaveformMatch.matches(wave.map { $0 * 0.05 }, wave))
        #expect(!WaveformMatch.matches(wave, Self.noise(2)))
        #expect(!WaveformMatch.matches([Float](repeating: 0, count: 6000), wave))
        #expect(!WaveformMatch.matches(wave, [Float](repeating: 0, count: 6000)))
        #expect(!WaveformMatch.matches([], []))
        #expect(!WaveformMatch.matches(wave, []))
        // The same waveform upside down is no match: a correlation is wanted, not a magnitude.
        #expect(!WaveformMatch.matches(wave, wave.map { -$0 }))
    }

    @Test(arguments: [0, 1, 2, 91, 198, 512, 1023, 1024])
    func aRenderThatLeadsOrTrailsByUpToABlockMatches(shift: Int) {
        let wave = Self.noise(1)
        // The same samples, one render starting `shift` frames into them: it leads, or it trails.
        #expect(WaveformMatch.matches(wave, Array(wave.dropFirst(shift))), "other leads by \(shift)")
        #expect(WaveformMatch.matches(Array(wave.dropFirst(shift)), wave), "reference leads by \(shift)")
        let padded = [Float](repeating: 0, count: shift) + wave
        #expect(WaveformMatch.matches(wave, padded), "other trails by \(shift)")
        #expect(WaveformMatch.matches(padded, wave), "reference trails by \(shift)")
    }

    @Test func aRenderOutOfStepByMoreThanABlockIsAnotherRender() {
        let wave = Self.noise(1)
        #expect(WaveformMatch.matches(wave, Array(wave.dropFirst(WaveformMatch.maxLag))))
        #expect(!WaveformMatch.matches(wave, Array(wave.dropFirst(WaveformMatch.maxLag + 1))))
        #expect(!WaveformMatch.matches(Array(wave.dropFirst(WaveformMatch.maxLag + 1)), wave))
        // A shift that is a block and a half leaves the render too short to be the same one.
        #expect(!WaveformMatch.matches(wave, Array(wave.dropFirst(1536))))
    }

    @Test func aQuietReferenceThatIsCutShortAndOutOfStepMatchesTheVoiceAtFullLevel() {
        // The measured case: VoiceOver's volume at 5 % renders at about -44 dB, in whole blocks, 91 frames
        // ahead of the plain render of the same voice.
        let voice = Self.noise(7, count: 92_018)
        let reference = Self.quiet(Array(voice.dropFirst(91).dropLast(700)), at: -44.2)
        #expect(abs(Self.rmsDecibels(reference) + 44.2) < 0.5)
        #expect(WaveformMatch.matches(reference, voice))
        // Another voice's plain render at the same length is not it, at any shift.
        #expect(!WaveformMatch.matches(reference, Self.noise(8, count: 92_018)))
        #expect(WaveformMatch.bestCorrelation(reference, Self.noise(8, count: 92_018)) < 0.2)
        // The 16-bit steps of a quieter reference still leave the voice found: -60 dB is about 33 steps of rms.
        let fainter = Self.quiet(Array(voice.dropFirst(91).dropLast(700)), at: -60)
        #expect(WaveformMatch.matches(fainter, voice))
    }

    @Test(arguments: [(91, 1023), (198, 1023), (512, 1023), (1024, 1023), (91, 1009), (91, 1010), (1024, 1)])
    func aLeadAndTheCutAtTheEndOfARenderAddUpWithinTheSlack(lead: Int, cut: Int) {
        // The render leads the plain one by `lead` frames and ends at a block boundary, up to a block less one short
        // of it: the two differ in length by up to `lead + cut`, which is no reason to compare them any less.
        let voice = Self.noise(7, count: 8000)
        let render = Array(voice.dropFirst(lead).dropLast(cut))
        #expect(abs(render.count - voice.count) <= WaveformMatch.lengthSlack)
        #expect(WaveformMatch.matches(render, voice), "lead \(lead), cut \(cut)")
        #expect(WaveformMatch.matches(voice, render), "lead \(lead), cut \(cut)")
        #expect(WaveformMatch.matches(Self.quiet(render, at: -44), voice), "quiet, lead \(lead), cut \(cut)")
    }

    @Test func theShiftIsInFramesWhateverTheRate() {
        // 4 ms is 66 frames at 16 kHz, 91 at 22.05 kHz, 98 at 24 kHz and 198 at 48 kHz.
        for (rate, frames) in [(16_000, 66), (22_050, 91), (24_000, 98), (48_000, 198)] {
            let wave = Self.noise(UInt32(rate), count: rate / 2)
            #expect(WaveformMatch.matches(Self.quiet(Array(wave.dropFirst(frames)), at: -44), wave), "\(rate) Hz")
        }
    }

    @Test func aVoiceSpokenAtAnotherSpeedIsNotTheSameWaveform() {
        let wave = Self.noise(3, count: 8000)
        // The same samples played 4 % faster: shorter by 320 frames, and drifting a frame in every 25 apart.
        let faster = (0..<7680).map { wave[min(wave.count - 1, Int((Double($0) * 1.04).rounded()))] }
        #expect(!WaveformMatch.matches(faster, wave))
        // And ten percent slower.
        let slower = (0..<8800).map { wave[min(wave.count - 1, Int((Double($0) / 1.1).rounded()))] }
        #expect(!WaveformMatch.matches(slower, wave))
    }

    @Test func theThresholdSeparatesTheSameWaveformFromOneThatIsOnlyAlike() {
        let wave = Self.noise(1)
        let other = Self.noise(2)
        // A correlation of 1 / sqrt(1 + n²) for noise n times the wave's own: 0.9996 and 0.989.
        let nearly = zip(wave, other).map { $0 + 0.03 * $1 }
        let alike = zip(wave, other).map { $0 + 0.15 * $1 }
        #expect(WaveformMatch.bestCorrelation(wave, nearly) > 0.9993)
        #expect(WaveformMatch.matches(wave, nearly))
        let worst = WaveformMatch.bestCorrelation(wave, alike)
        #expect(worst < 0.995 && worst > 0.98, "\(worst)")
        #expect(!WaveformMatch.matches(wave, alike))
    }

    @Test func rendersThatDifferInLengthByMoreThanTheSlackAreNotCompared() {
        let wave = Self.noise(1)
        #expect(WaveformMatch.matches(wave, Array(wave.dropLast(WaveformMatch.lengthSlack))))
        #expect(!WaveformMatch.matches(wave, Array(wave.dropLast(WaveformMatch.lengthSlack + 1))))
        #expect(WaveformMatch.matches(Array(wave.dropLast(300)), wave))
    }

    @Test func aWholeLengthRenderIsComparedAtEveryShift() {
        // The length of the render measured on a phone, 92018 frames: every one of the 2049 shifts is taken.
        let voice = Self.noise(11, count: 92_018)
        #expect(WaveformMatch.bestCorrelation(voice, voice) > 0.99999)
        #expect(WaveformMatch.bestCorrelation(voice, Array(voice.dropFirst(91))) > 0.99999)
        #expect(WaveformMatch.bestCorrelation(voice, Self.noise(12, count: 92_018)) < 0.1)
    }
}
