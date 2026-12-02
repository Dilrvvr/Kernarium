// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing

@testable import AndariumCore

/// What the host keeps of the tool's session, and when it lets the policy see
/// it: four NOW a second, newest wins, wrapping serials, one held picture.
struct MediaBridgeModelTests {
    private func playing(
        serial: UInt32, title: String = "Song", package: String = "org.example.player", artwork: UInt32 = 0
    ) -> MediaBridgeEvent {
        .now(MediaBridgeNow(
            serial: serial,
            session: MediaBridgeNow.Playing(
                package: package, state: 3, positionMs: 1000, speed: 1, actions: 0x1_7F, usage: 1, contentType: 2,
                playbackType: 1, title: title, artist: "", album: "", durationMs: 60_000, artworkID: artwork)))
    }

    private func picture(_ id: UInt32) -> MediaBridgeEvent {
        .artwork(MediaBridgeArtwork(id: id, width: 1, height: 1, rgba: Data([1, 2, 3, 4])))
    }

    private func title(_ model: MediaBridgeModel) -> String? {
        if case .session(let session?) = model.reading.outcome { return session.title }
        return nil
    }

    @Test func nothingIsKnownUntilTheFirstNow() {
        var model = MediaBridgeModel()
        #expect(model.reading.outcome == .unreadable && !model.hasReading)
        #expect(model.receive(.hello(MediaBridgeHello(version: 1, artworkSide: 512, flags: 0)), at: 0) == .none)
        #expect(model.reading.outcome == .unreadable)
        #expect(model.receive(playing(serial: 0), at: 0) == .changed)
        #expect(model.hasReading && model.shownPackage == "org.example.player")
    }

    @Test func noSessionIsAnAnswerAndClearsTheShownPackage() {
        var model = MediaBridgeModel()
        _ = model.receive(playing(serial: 0), at: 0)
        #expect(model.receive(.now(MediaBridgeNow(serial: 1, session: nil)), at: 1) == .changed)
        #expect(model.reading.outcome == .session(nil) && model.shownPackage == nil)
    }

    @Test func atMostFourFramesAreAppliedASecondAndTheNewestWins() {
        var model = MediaBridgeModel()
        #expect(model.receive(playing(serial: 0, title: "a"), at: 10) == .changed)
        #expect(model.receive(playing(serial: 1, title: "b"), at: 10.1) == .hold(until: 10.25))
        #expect(model.receive(playing(serial: 2, title: "c"), at: 10.2) == .hold(until: 10.25))
        #expect(title(model) == "a")
        // Asked too early: still held, with the time it waits for.
        #expect(model.release(at: 10.2) == .hold(until: 10.25))
        #expect(model.release(at: 10.25) == .changed)
        #expect(title(model) == "c")
        #expect(model.release(at: 11) == .none)
        // A frame after the interval applies at once, and drops what was held.
        #expect(model.receive(playing(serial: 3, title: "d"), at: 10.3) == .hold(until: 10.5))
        #expect(model.receive(playing(serial: 4, title: "e"), at: 12) == .changed)
        #expect(title(model) == "e")
        #expect(model.release(at: 13) == .none)
    }

    @Test func aFrameOlderThanTheNewestIsDroppedAcrossTheWrap() {
        var model = MediaBridgeModel()
        _ = model.receive(playing(serial: 100, title: "new"), at: 0)
        #expect(model.receive(playing(serial: 99, title: "old"), at: 5) == .none)
        #expect(model.receive(playing(serial: 100, title: "same"), at: 5) == .changed)
        // Across the wrap: 5 comes after 4294967290.
        var wrapped = MediaBridgeModel()
        _ = wrapped.receive(playing(serial: 4_294_967_290, title: "a"), at: 0)
        #expect(wrapped.receive(playing(serial: 5, title: "b"), at: 1) == .changed)
        #expect(wrapped.receive(playing(serial: 4_294_967_291, title: "late"), at: 2) == .none)
        #expect(title(wrapped) == "b")
        #expect(MediaBridgeModel.isOlder(1, than: 2) && !MediaBridgeModel.isOlder(2, than: 1) && !MediaBridgeModel.isOlder(2, than: 2))
        #expect(MediaBridgeModel.isOlder(UInt32.max, than: 3) && !MediaBridgeModel.isOlder(3, than: UInt32.max))
        #expect(!MediaBridgeModel.isOlder(0, than: 0x8000_0000) && MediaBridgeModel.isOlder(0, than: 0x7FFF_FFFF))
    }

    private func shown(_ model: MediaBridgeModel) -> MediaSession? {
        if case .session(let session) = model.reading.outcome { return session }
        return nil
    }

    @Test func aNowNamesThePictureBeforeItAndTheSessionCarriesTheHostsToken() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(9), at: 0)
        _ = model.receive(playing(serial: 0, artwork: 9), at: 0)
        // The key is the host's token of the frame (the first is 1), not the tool's id.
        let token = shown(model)?.artworkID
        #expect(token == 1)
        #expect(model.artwork(id: 1)?.rgba == Data([1, 2, 3, 4]) && model.artwork(id: 9) == nil)
        // A NOW that names another picture shows none; the same package keeps the one it holds.
        _ = model.receive(playing(serial: 1, artwork: 10), at: 1)
        #expect(shown(model)?.artworkID == nil && model.artwork(id: 0) == nil)
        _ = model.receive(playing(serial: 2, artwork: 9), at: 2)
        #expect(shown(model)?.artworkID == 1)
        // The newer picture replaces the older: one is held, and it has a new token.
        _ = model.receive(picture(11), at: 3)
        _ = model.receive(playing(serial: 3, artwork: 11), at: 3)
        #expect(shown(model)?.artworkID == 2)
        #expect(model.artwork(id: 1) == nil && model.artwork(id: 2) != nil)
    }

    @Test func aPictureOfTheSameIdIsAnotherPictureWithAnotherToken() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(7), at: 0)
        _ = model.receive(playing(serial: 0, artwork: 7), at: 0)
        let first = shown(model)?.artworkID
        // The tool derives ids from content, and another picture can share one.
        _ = model.receive(.artwork(MediaBridgeArtwork(id: 7, width: 1, height: 1, rgba: Data([9, 9, 9, 9]))), at: 2)
        _ = model.receive(playing(serial: 1, artwork: 7), at: 2)
        let second = shown(model)?.artworkID
        #expect(first != nil && second != nil && first != second)
        #expect(model.artwork(id: first ?? 0) == nil)
        #expect(model.artwork(id: second ?? 0)?.rgba == Data([9, 9, 9, 9]))
    }

    @Test func aPictureIsNeverShownForAnotherPackageThanTheOneItCameWith() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(7), at: 0)
        _ = model.receive(playing(serial: 0, package: "org.example.a", artwork: 7), at: 0)
        #expect(shown(model)?.artworkID == 1)
        // Another package names the same id and the tool did not send a picture: none is shown.
        _ = model.receive(playing(serial: 1, package: "org.example.b", artwork: 7), at: 1)
        #expect(shown(model)?.package == "org.example.b" && shown(model)?.artworkID == nil)
        #expect(model.artwork(id: 1) == nil, "the picture went with the session that had it")
        // Back to the first package: its picture is gone too, and its id names nothing.
        _ = model.receive(playing(serial: 2, package: "org.example.a", artwork: 7), at: 2)
        #expect(shown(model)?.artworkID == nil)
        // A picture sent for the new session is shown for it, and for no other.
        _ = model.receive(picture(7), at: 3)
        _ = model.receive(playing(serial: 3, package: "org.example.b", artwork: 7), at: 3)
        #expect(shown(model)?.artworkID == 2)
        _ = model.receive(playing(serial: 4, package: "org.example.a", artwork: 7), at: 4)
        #expect(shown(model)?.artworkID == nil && model.artwork(id: 2) == nil)
    }

    @Test func aPictureGoesWhenTheSessionEndsOrChangesPackage() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(7), at: 0)
        _ = model.receive(playing(serial: 0, artwork: 7), at: 0)
        _ = model.receive(.now(MediaBridgeNow(serial: 1, session: nil)), at: 1)
        #expect(model.artwork(id: 1) == nil)
        _ = model.receive(playing(serial: 2, artwork: 7), at: 2)
        #expect(shown(model)?.artworkID == nil)
        // The first NOW after a picture that does not name it ends the picture.
        _ = model.receive(picture(8), at: 3)
        _ = model.receive(playing(serial: 3, artwork: 0), at: 3)
        _ = model.receive(playing(serial: 4, artwork: 8), at: 4)
        #expect(shown(model)?.artworkID == nil)
    }

    @Test func aNowThatWaitsForItsTurnCannotTakeThePictureSentForTheNext() {
        var model = MediaBridgeModel()
        _ = model.receive(playing(serial: 0, package: "org.example.a", artwork: 0), at: 10)
        // The next NOW of the old session names an id and waits; the picture of that id then comes
        // (it is for the NOW after it) and the held NOW is applied before that one arrives.
        _ = model.receive(playing(serial: 1, package: "org.example.a", artwork: 5), at: 10.1)
        _ = model.receive(picture(5), at: 10.12)
        #expect(model.release(at: 10.25) == .changed)
        #expect(shown(model)?.package == "org.example.a" && shown(model)?.artworkID == nil)
        _ = model.receive(playing(serial: 2, package: "org.example.b", artwork: 5), at: 10.3)
        #expect(model.release(at: 10.5) == .changed)
        #expect(shown(model)?.package == "org.example.b" && shown(model)?.artworkID == 1)
    }

    @Test func aNowDroppedForItsSerialConsumesItsClaimOnThePicture() {
        var model = MediaBridgeModel()
        _ = model.receive(playing(serial: 2, package: "org.example.b", artwork: 0), at: 0)
        // A picture and the NOW of an older serial that follows it (it is dropped, and the picture
        // was sent for it): a later NOW cannot claim that picture by naming the same wire id.
        _ = model.receive(picture(7), at: 1)
        #expect(model.receive(playing(serial: 1, package: "org.example.a", artwork: 7), at: 1) == .none)
        _ = model.receive(playing(serial: 3, package: "org.example.b", artwork: 7), at: 2)
        #expect(shown(model)?.artworkID == nil, "B took the picture that was sent for A")
    }

    @Test func aHeldSessionEndTakesThePictureAwayEvenWhenANewNowReplacesIt() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(7), at: 0)
        _ = model.receive(playing(serial: 0, artwork: 7), at: 0)
        #expect(shown(model)?.artworkID == 1)
        // The session ends and the end waits for its turn; a NOW of the same package replaces it
        // before it is applied, and names the picture of the session that ended.
        #expect(model.receive(.now(MediaBridgeNow(serial: 1, session: nil)), at: 0.1) == .hold(until: 0.25))
        _ = model.receive(playing(serial: 2, artwork: 7), at: 0.15)
        #expect(model.release(at: 0.25) == .changed)
        #expect(shown(model)?.artworkID == nil, "the picture of the session that ended came back")
        #expect(model.artwork(id: 1) == nil)
    }

    @Test func aHeldSessionEndAppliedLaterDoesNotDeleteThePictureSentAfterIt() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(7), at: 0)
        _ = model.receive(playing(serial: 0, package: "org.example.a", artwork: 7), at: 0)
        _ = model.receive(.now(MediaBridgeNow(serial: 1, session: nil)), at: 0.1)
        // The picture of the next session arrives while the end waits; the end is applied; the NOW
        // that names the picture follows.
        _ = model.receive(picture(9), at: 0.12)
        #expect(model.release(at: 0.25) == .changed)
        _ = model.receive(playing(serial: 2, package: "org.example.b", artwork: 9), at: 0.3)
        #expect(model.release(at: 0.5) == .changed)
        #expect(shown(model)?.package == "org.example.b" && shown(model)?.artworkID == 2)
        #expect(model.artwork(id: 2)?.id == 9)
    }

    @Test func aPictureAnswersOnlyOnceItIsBoundToTheShownSession() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(7), at: 0)
        // Taken, not yet claimed by a NOW: no key names it.
        #expect(model.artwork(id: 1) == nil)
        _ = model.receive(playing(serial: 0, package: "org.example.a", artwork: 7), at: 0)
        #expect(model.artwork(id: 1) != nil)
        // Bound to a NOW that waits for its turn, the session shown is still the old one.
        _ = model.receive(picture(8), at: 0.1)
        _ = model.receive(playing(serial: 1, package: "org.example.b", artwork: 8), at: 0.15)
        #expect(model.artwork(id: 2) == nil, "not the shown session's picture yet")
        #expect(model.release(at: 0.3) == .changed)
        #expect(model.artwork(id: 2) != nil)
    }

    @Test func tokensContinueFromTheLastOfAnEarlierStream() {
        var first = MediaBridgeModel()
        _ = first.receive(picture(7), at: 0)
        _ = first.receive(picture(8), at: 1)
        #expect(first.lastToken == 2)
        var second = MediaBridgeModel(tokensAfter: first.lastToken)
        _ = second.receive(picture(7), at: 0)
        _ = second.receive(playing(serial: 0, artwork: 7), at: 0)
        #expect(shown(second)?.artworkID == 3, "the first picture of the next stream reuses a token")
    }

    @Test func everyAppliedFrameHasATokenThatReadingsOfItShare() {
        var model = MediaBridgeModel()
        _ = model.receive(playing(serial: 0), at: 0)
        let first = shown(model)?.frame
        #expect(first != nil)
        // Reading the held frame again is the same frame.
        #expect(shown(model)?.frame == first)
        // A frame that waits for its turn changes nothing until it applies.
        _ = model.receive(playing(serial: 1), at: 0.1)
        #expect(shown(model)?.frame == first)
        #expect(model.release(at: 0.25) == .changed)
        let second = shown(model)?.frame
        #expect(second != nil && second != first)
        // A picture that clears the shown artwork is not a new frame.
        _ = model.receive(picture(9), at: 1)
        _ = model.receive(playing(serial: 2, artwork: 9), at: 1)
        let third = shown(model)?.frame
        _ = model.receive(.artworkRefused, at: 1.5)
        #expect(shown(model)?.artworkID == nil && shown(model)?.frame == third)
    }

    @Test func aFrameTokenIsNotTheToolsSerialAndIsNotGivenTwiceInARun() {
        var first = MediaBridgeModel()
        _ = first.receive(playing(serial: 0), at: 0)
        _ = first.receive(playing(serial: 1), at: 1)
        #expect(first.lastFrame == 2)
        // The next stream's serial counts from 0 again, whatever the last said.
        var second = MediaBridgeModel(tokensAfter: first.lastToken, framesAfter: first.lastFrame)
        _ = second.receive(playing(serial: 1), at: 0)
        #expect(shown(second)?.frame == 3 && shown(second)?.frame != shown(first)?.frame)
        // A frame that repeats the serial of the last one is a frame of its own.
        _ = second.receive(playing(serial: 1), at: 1)
        #expect(shown(second)?.frame == 4)
        // No session is no frame.
        _ = second.receive(.now(MediaBridgeNow(serial: 2, session: nil)), at: 2)
        #expect(second.reading.outcome == .session(nil))
    }

    @Test func aRefusedPictureTakesTheHeldOneAway() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(9), at: 0)
        _ = model.receive(.artworkRefused, at: 0.5)
        #expect(model.artwork(id: 1) == nil)
        _ = model.receive(playing(serial: 0, artwork: 9), at: 1)
        guard case .session(let session?) = model.reading.outcome else { Issue.record("no session"); return }
        #expect(session.artworkID == nil)
    }

    @Test func aRefusalClearsThePublishedArtworkAndSaysSo() {
        var model = MediaBridgeModel()
        _ = model.receive(picture(9), at: 0)
        _ = model.receive(playing(serial: 0, artwork: 9), at: 0)
        #expect(shown(model)?.artworkID == 1)
        // The refusal changes the card: the session no longer names a picture, with no NOW after it.
        #expect(model.receive(.artworkRefused, at: 0.5) == .changed)
        #expect(shown(model)?.artworkID == nil && model.artwork(id: 1) == nil)
        // A refusal that changes nothing the card shows says nothing.
        #expect(model.receive(.artworkRefused, at: 0.6) == .none)
    }

    @Test func theSessionIsOfTheBridgeAndStatesNoUpdateTime() {
        var model = MediaBridgeModel()
        _ = model.receive(playing(serial: 0), at: 0)
        guard case .session(let session?) = model.reading.outcome else { Issue.record("no session"); return }
        #expect(session.source == .bridge && session.canSeek && session.updatedMs == 0)
        #expect(session.durationMs == 60_000 && session.playbackType == 1 && session.usage == 1)
        #expect(session.speed == 1 && session.positionMs == 1000)
        #expect(MediaBridgeModel().reading.uptimeMs == nil)
    }

    // MARK: Restarts

    @Test func eachFailureDoublesTheWaitUpToAMinuteAndEightEndTheAsking() {
        var policy = MediaBridgeRestartPolicy()
        #expect(policy.mayStart(at: 0))
        var now = 100.0
        var waits: [Double] = []
        for _ in 0..<8 {
            #expect(policy.mayStart(at: now))
            policy.ended(at: now, ran: nil, violated: false)
            waits.append(policy.wait(at: now))
            now += policy.wait(at: now)
        }
        #expect(waits == [1, 2, 4, 8, 16, 32, 60, 60])
        #expect(policy.givenUp && !policy.mayStart(at: now + 1e9))
        policy.reset()
        #expect(!policy.givenUp && policy.mayStart(at: 0))
    }

    @Test func aHealthyRunClearsTheFailures() {
        var policy = MediaBridgeRestartPolicy()
        policy.ended(at: 10, ran: nil, violated: false)
        policy.ended(at: 12, ran: 3, violated: false)
        #expect(policy.failures == 2)
        policy.ended(at: 100, ran: 10, violated: false)
        #expect(policy.failures == 0 && policy.mayStart(at: 100))
        policy.ended(at: 200, ran: 9.9, violated: false)
        #expect(policy.failures == 1 && !policy.mayStart(at: 200))
    }

    @Test func aStreamThatBrokeTheProtocolWaitsAtLeastTenSecondsAndIsNeverHealthy() {
        var policy = MediaBridgeRestartPolicy()
        policy.ended(at: 0, ran: 500, violated: true)
        #expect(policy.failures == 1 && policy.wait(at: 0) == 10)
        policy.ended(at: 10, ran: 500, violated: true)
        #expect(policy.wait(at: 10) == 10)
        policy.ended(at: 20, ran: nil, violated: true)
        #expect(policy.wait(at: 20) == 10)
        policy.ended(at: 30, ran: nil, violated: true)
        #expect(policy.wait(at: 30) == 10)
        policy.ended(at: 40, ran: nil, violated: true)
        #expect(policy.wait(at: 40) == 16)
    }
}
