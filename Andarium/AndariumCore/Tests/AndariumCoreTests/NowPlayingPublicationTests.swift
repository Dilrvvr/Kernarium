// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

struct NowPlayingPublicationTests {
    /// `shouldPublish` mutates, which `#expect` cannot hold: check it here.
    private func publish(
        _ publication: inout NowPlayingPublication, _ plan: NowPlayingPlan?, now: Double, expecting: Bool,
        sourceLocation: SourceLocation = #_sourceLocation
    ) {
        let answer = publication.shouldPublish(plan, now: now)
        #expect(answer == expecting, sourceLocation: sourceLocation)
    }

    private func plan(
        state: Int = AndroidPlayback.playing, title: String = "Tone", position: Int64 = 1_000, sounding: Bool = true,
        now: Double = 100
    ) -> NowPlayingPlan? {
        NowPlayingPlan.make(
            state: mediaState(musicSession(state: state, title: title, positionMs: position), sounding: sounding, at: now),
            mode: .media, now: now)
    }

    @Test func theFirstPlanIsPublishedAndTheSameOneIsNot() {
        var publication = NowPlayingPublication()
        publish(&publication, plan(), now: 100, expecting: true)
        publish(&publication, plan(), now: 100, expecting: false)
    }

    @Test func noCardIsPublishedOnlyAfterACard() {
        var publication = NowPlayingPublication()
        publish(&publication, nil, now: 100, expecting: false)
        publish(&publication, plan(), now: 100, expecting: true)
        publish(&publication, nil, now: 101, expecting: true)
        publish(&publication, nil, now: 102, expecting: false)
    }

    @Test func thePassingOfTimeIsNotAChangeWhilePlaying() {
        var publication = NowPlayingPublication()
        let state = mediaState(musicSession(positionMs: 1_000), at: 100)
        publish(&publication, NowPlayingPlan.make(state: state, mode: .media, now: 100), now: 100, expecting: true)
        // Ten seconds later the position is ten seconds on, as iOS has it.
        publish(&publication, NowPlayingPlan.make(state: state, mode: .media, now: 110), now: 110, expecting: false)
    }

    @Test func aSeekOrASkipIsAChange() {
        var publication = NowPlayingPublication()
        var state = mediaState(musicSession(positionMs: 1_000), at: 100)
        publish(&publication, NowPlayingPlan.make(state: state, mode: .media, now: 100), now: 100, expecting: true)
        // The position is ten seconds on where the clock says two have passed.
        state.update(session: musicSession(positionMs: 11_000), at: 102)
        publish(&publication, NowPlayingPlan.make(state: state, mode: .media, now: 102), now: 102, expecting: true)
    }

    @Test func aFieldTheStateOrTheCommandsAreAChange() {
        var publication = NowPlayingPublication()
        _ = publication.shouldPublish(plan(), now: 100)
        publish(&publication, plan(title: "Other"), now: 101, expecting: true)
        publish(&publication, plan(state: AndroidPlayback.paused, sounding: false), now: 102, expecting: true)
    }

    @Test func resetPublishesTheNextPlanAgain() {
        var publication = NowPlayingPublication()
        _ = publication.shouldPublish(plan(), now: 100)
        publication.reset()
        publish(&publication, plan(), now: 100, expecting: true)
    }

    @Test func wouldPublishAnswersAsShouldPublishDoesAndRemembersNothing() {
        var publication = NowPlayingPublication()
        #expect(publication.wouldPublish(plan(), now: 100))
        // Asked twice, it says the same: it published nothing.
        #expect(publication.wouldPublish(plan(), now: 100))
        publish(&publication, plan(), now: 100, expecting: true)
        #expect(!publication.wouldPublish(plan(), now: 100))
        #expect(publication.wouldPublish(plan(title: "Next"), now: 101))
        #expect(!publication.wouldPublish(plan(), now: 101))
    }

    // MARK: How long a change waits to be written

    /// The card of a session that played and was paused: it keeps its card.
    private func pausedPlan(title: String = "Tone") -> NowPlayingPlan? {
        var state = mediaState(musicSession(title: title), at: 100)
        state.update(session: musicSession(state: AndroidPlayback.paused, title: title), at: 101)
        return NowPlayingPlan.make(state: state, mode: .media, now: 101)
    }

    private func waits(
        _ publication: NowPlayingPublication, _ plan: NowPlayingPlan?, shown: NowPlayingPlan?, lastWrite: Double?,
        now: Double
    ) -> Double? {
        publication.wait(for: plan, shown: shown, lastWrite: lastWrite, now: now)
    }

    @Test func aChangeInsideTheIntervalWaitsForItsEnd() throws {
        var publication = NowPlayingPublication()
        let shown = plan()
        _ = publication.shouldPublish(shown, now: 100)
        let wait = try #require(waits(publication, plan(title: "Other"), shown: shown, lastWrite: 100, now: 100.3))
        #expect(abs(wait - 0.7) < 1e-9)
        #expect(waits(publication, plan(title: "Other"), shown: shown, lastWrite: 100, now: 101) == nil)
        // Nothing to write waits for nothing; the first write is at once.
        #expect(waits(publication, plan(), shown: shown, lastWrite: 100, now: 100.3) == nil)
        #expect(waits(NowPlayingPublication(), plan(), shown: nil, lastWrite: nil, now: 100) == nil)
        // The card taken away waits as well.
        #expect(waits(publication, nil, shown: shown, lastWrite: 100, now: 100.3) != nil)
    }

    @Test func aChangeOfPlayingAndPausedWaitsAQuarterSecondAtMost() throws {
        var publication = NowPlayingPublication()
        let playing = plan()
        _ = publication.shouldPublish(playing, now: 100)
        let paused = pausedPlan()
        #expect(paused?.playback == .paused && playing?.playback == .playing)
        // 0.1 s after the last write: the rest of a quarter second.
        let wait = try #require(waits(publication, paused, shown: playing, lastWrite: 100, now: 100.1))
        #expect(abs(wait - 0.15) < 1e-9)
        // 0.3 s after it, and the glyph is written at once, not at 1.0 s.
        #expect(waits(publication, paused, shown: playing, lastWrite: 100, now: 100.3) == nil)
        // A paused card that plays again, the same.
        var other = NowPlayingPublication()
        _ = other.shouldPublish(paused, now: 200)
        #expect(waits(other, playing, shown: paused, lastWrite: 200, now: 200.3) == nil)
        // A change that is not that keeps the interval, and so does a flip that
        // comes with a card of another session taken away.
        #expect(waits(other, pausedPlan(title: "Other"), shown: paused, lastWrite: 200, now: 200.3) != nil)
    }

    @Test func aGuestThatFlipsAtWillGetsAWriteEveryQuarterSecondAtMost() {
        var publication = NowPlayingPublication()
        let playing = plan()
        let paused = pausedPlan()
        var shown = playing
        _ = publication.shouldPublish(playing, now: 100)
        var lastWrite = 100.0
        var writes = 0
        for step in 1...400 {
            let now = 100 + Double(step) * 0.01
            let plan = step.isMultiple(of: 2) ? playing : paused
            if waits(publication, plan, shown: shown, lastWrite: lastWrite, now: now) == nil, publication.shouldPublish(plan, now: now) {
                shown = plan
                lastWrite = now
                writes += 1
            }
        }
        // Four seconds of flipping at a hundred a second.
        #expect(writes <= 17 && writes >= 8)
    }
}
