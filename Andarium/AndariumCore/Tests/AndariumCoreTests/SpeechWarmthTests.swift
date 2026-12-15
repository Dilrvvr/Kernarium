// SPDX-License-Identifier: GPL-2.0-or-later
// Warmth of a voice on each synthesizer: kept per voice and slot, and gone after a while.

import AndariumCore
import Testing

struct SpeechWarmthTests {
    @Test func aVoiceIsWarmOnASynthesizerOnlyForALifetimeAfterItsRenderEnded() {
        var warmth = SpeechWarmth()
        #expect(!warmth.isWarm("a", slot: 0, at: 0))
        warmth.warmed("a", slot: 0, at: 10)
        #expect(warmth.isWarm("a", slot: 0, at: 10 + SpeechWarmth.lifetime))
        #expect(!warmth.isWarm("a", slot: 0, at: 10 + SpeechWarmth.lifetime + 0.001))
        // The other synthesizer and the other voice were never rendered.
        #expect(!warmth.isWarm("a", slot: 1, at: 10) && !warmth.isWarm("b", slot: 0, at: 10))
        // A render renews it.
        warmth.warmed("a", slot: 0, at: 150)
        #expect(warmth.isWarm("a", slot: 0, at: 150 + SpeechWarmth.lifetime))
    }

    @Test func eachSynthesizerAgesOnItsOwnAndIsRefreshedWhenItsWarmthReachesTheRefreshAge() {
        var warmth = SpeechWarmth()
        warmth.warmed("a", slot: 0, at: 0)
        warmth.warmed("a", slot: 1, at: 50)
        #expect(!warmth.needsRefresh("a", slot: 0, at: SpeechWarmth.refresh - 0.001))
        #expect(warmth.needsRefresh("a", slot: 0, at: SpeechWarmth.refresh))
        #expect(!warmth.needsRefresh("a", slot: 1, at: SpeechWarmth.refresh))
        #expect(warmth.needsRefresh("a", slot: 1, at: 50 + SpeechWarmth.refresh))
        #expect(warmth.due("a") == [SpeechWarmth.refresh, 50 + SpeechWarmth.refresh])
        // A voice no synthesizer rendered needs a render, and nothing is kept for it.
        #expect(warmth.needsRefresh("b", slot: 0, at: 0) && warmth.due("b").isEmpty)
    }

    @Test func aSynthesizerThatNeverRenderedTheVoiceIsDueWhenTheOtherOneIs() {
        var warmth = SpeechWarmth()
        warmth.warmed("a", slot: 1, at: 30)
        #expect(warmth.due("a") == [30 + SpeechWarmth.refresh, 30 + SpeechWarmth.refresh])
        warmth.warmed("a", slot: 0, at: 100)
        warmth.retire(slot: 0)
        #expect(!warmth.isWarm("a", slot: 0, at: 100) && warmth.isWarm("a", slot: 1, at: 100))
        #expect(warmth.due("a") == [30 + SpeechWarmth.refresh, 30 + SpeechWarmth.refresh])
    }

    @Test func voicesThatAreNotRetainedKeepNoWarmth() {
        var warmth = SpeechWarmth()
        for voice in ["a", "b", "c"] { warmth.warmed(voice, slot: 0, at: 0) }
        warmth.keepOnly(["a", "c"])
        #expect(!warmth.isWarm("b", slot: 0, at: 1) && warmth.isWarm("a", slot: 0, at: 1))
        warmth.forget("a")
        #expect(!warmth.isWarm("a", slot: 0, at: 1) && warmth.isWarm("c", slot: 0, at: 1))
        warmth.removeAll()
        #expect(warmth.due("c").isEmpty)
        // A slot that is not one of the two is ignored.
        warmth.warmed("c", slot: 2, at: 0)
        #expect(warmth.due("c").isEmpty && !warmth.isWarm("c", slot: 2, at: 0))
    }
}
