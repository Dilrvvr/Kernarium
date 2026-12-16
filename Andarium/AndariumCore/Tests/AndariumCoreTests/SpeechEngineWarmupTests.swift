// SPDX-License-Identifier: GPL-2.0-or-later
// The hidden render that loads the speech engine while the guest boots.

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing

@MainActor
struct SpeechEngineWarmupTests {
    @MainActor private final class Rig {
        let fake = FakeSpeechRenderer()
        let work = SpeechHostResources()
        var now: TimeInterval = 0
        var changes = 0

        init(voices: [SpeechVoice] = [FakeSpeechVoices.english, FakeSpeechVoices.chinese]) {
            work.updateVoices(voices, renderer: fake)
        }

        func make() -> SpeechEngineWarmup {
            let box = self
            let made = SpeechEngineWarmup(work: work, renderer: fake, now: { box.now })
            made.onChange = { box.changes += 1 }
            return made
        }
    }

    @Test func eachTagRendersOneShortPhraseInOrderAndTheEngineCountsAsLoaded() {
        let rig = Rig()
        let warmup = rig.make()
        var texts: [String] = []
        rig.fake.onRender = { text, _, _ in texts.append(text) }
        warmup.begin(tags: ["zh-CN", "en-US"])
        #expect(rig.fake.selected.map(\.identifier) == ["chinese"])
        #expect(warmup.deadline == SpeechEngineWarmup.timeout)
        #expect(!rig.work.engineLoaded)
        rig.fake.emit(.pcm(Data([1, 0]), nonSilent: true))
        rig.fake.emit(.finished)
        #expect(rig.work.engineLoaded)
        #expect(rig.fake.selected.map(\.identifier) == ["chinese", "english"])
        rig.fake.emit(.finished)
        #expect(texts == ["1.", "1."])
        #expect(warmup.deadline == nil)
        #expect(rig.work.retention.releaseAt == SpeechRetention.idleDuration)
        // Once in a run, and never again after the engine has loaded.
        warmup.begin(tags: ["en-US"])
        #expect(rig.fake.tokens.count == 2)
    }

    @Test func aTagWithoutAVoiceIsSkipped() {
        let rig = Rig(voices: [FakeSpeechVoices.english])
        let warmup = rig.make()
        warmup.begin(tags: ["ja-JP", "en-US"])
        #expect(rig.fake.selected.map(\.identifier) == ["english"])
    }

    @Test func aFailedRenderEndsTheWarmupWithoutLoadingTheEngine() {
        let rig = Rig()
        let warmup = rig.make()
        warmup.begin(tags: ["zh-CN", "en-US"])
        rig.fake.emit(.failed)
        #expect(rig.fake.selected.count == 1)
        #expect(!rig.work.engineLoaded)
        #expect(warmup.deadline == nil)
        #expect(rig.changes == 1)
    }

    @Test func anOpeningSessionEndsTheRenderAndTheRestOfTheQueue() {
        let rig = Rig()
        let warmup = rig.make()
        warmup.begin(tags: ["zh-CN", "en-US"])
        warmup.cancel()
        #expect(rig.fake.prewarmsCancelled == [1])
        #expect(warmup.deadline == nil)
        // A late event of the cancelled render changes nothing.
        rig.fake.emit(.finished, token: 1)
        #expect(!rig.work.engineLoaded)
        #expect(rig.fake.selected.count == 1)
    }

    @Test func aRenderThatNeverEndsIsCancelledAtItsDeadline() {
        let rig = Rig()
        let warmup = rig.make()
        warmup.begin(tags: ["en-US"])
        rig.now = SpeechEngineWarmup.timeout - 0.001
        warmup.poll()
        #expect(rig.fake.prewarmsCancelled.isEmpty)
        rig.now = SpeechEngineWarmup.timeout
        warmup.poll()
        #expect(rig.fake.prewarmsCancelled == [1])
        #expect(warmup.deadline == nil)
    }

    @Test func nothingRendersWhileTheHostIsUnavailable() {
        let rig = Rig()
        let warmup = rig.make()
        rig.work.setRecording(true)
        warmup.begin(tags: ["en-US"])
        #expect(rig.fake.tokens.isEmpty)
        rig.work.setRecording(false)
        warmup.begin(tags: ["en-US"])
        #expect(rig.fake.tokens.count == 1)
    }
}
