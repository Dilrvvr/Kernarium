// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The golden inputs of the parser (`tests/unit/andarium/fixtures`): texts in
/// the shape Android 17 writes `dumpsys media_session` for the image's music
/// app, with synthetic process ids and intent identifiers.
enum MediaDumpFixture {
    static func text(_ name: String) throws -> String {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/media-session-dump-r29\(name).txt")
        return try String(contentsOf: url, encoding: .utf8)
    }
}

struct MediaGoldenTests {
    private func chosen(_ name: String) throws -> (MediaSessionDump, MediaSessionDump.Entry) {
        let dump = MediaSessionDump.parse(try MediaDumpFixture.text(name))
        return (dump, try #require(dump.chosen))
    }

    @Test func thePlayingSession() throws {
        let (dump, entry) = try chosen("")
        #expect(dump.elapsedMs == 168_980)
        #expect(dump.entries.count == 1 && !dump.wasCut)
        #expect(entry.isMediaButton && entry.active && entry.userId == 0)
        #expect(entry.identity.hasSuffix("org.lineageos.twelve/androidx.media3.session.id./1 (userId=0)"))
        let session = entry.session
        #expect(session.package == "org.lineageos.twelve")
        #expect(session.state == AndroidPlayback.playing)
        #expect(session.positionMs == 0)
        #expect(session.speed == 1)
        #expect(session.updatedMs == 166_574)
        #expect(session.actions.rawValue == 7_340_027)
        #expect(session.usage == 1 && session.playbackType == MediaSession.localPlayback)
        #expect(session.title == "Probe Tone One")
        #expect(session.artist == "Probe Artist")
        #expect(session.album == "Probe Album")
        #expect(session.source == .dump && session.durationMs == -1 && session.artworkID == nil)
        #expect(MediaRule.refusal(of: session) == nil)
    }

    @Test func theSessionOffersTheCommandsTwelveOffers() throws {
        let (_, entry) = try chosen("")
        // Next and previous, so no skips of 15 seconds; no seek on a dump.
        #expect(NowPlayingPlan.commands(for: entry.session) ==
                [.play, .pause, .togglePlayPause, .nextTrack, .previousTrack, .stop])
    }

    @Test func thePlayingSessionHasACardWithTheCarriedPosition() throws {
        let (dump, entry) = try chosen("")
        var state = MediaState()
        state.update(session: entry.session, uptimeMs: dump.elapsedMs, at: 100)
        state.apply(.outputStarted, at: 100)
        let card = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 100))
        #expect(card.title == "Probe Tone One" && card.artist == "Probe Artist" && card.album == "Probe Album")
        #expect(card.playback == .playing && card.rate == 1)
        // 168 980 - 166 574 ms after position 0.
        #expect(card.elapsedSeconds == 2.406)
        #expect(card.artwork == .appIcon(package: "org.lineageos.twelve"))
    }

    @Test func thePausedSession() throws {
        let (dump, entry) = try chosen("-paused")
        #expect(dump.elapsedMs == 677_820)
        let session = entry.session
        #expect(session.state == AndroidPlayback.paused && !session.isPlaying)
        #expect(session.positionMs == 29_085 && session.speed == 0 && session.updatedMs == 675_706)
        #expect(session.actions.rawValue == 7_340_029)
        #expect(session.title == "Probe Tone Two")
        #expect(MediaRule.refusal(of: session) == .notPlaying)
        var state = MediaState()
        state.update(session: session, uptimeMs: dump.elapsedMs, at: 100)
        #expect(state.positionSeconds(at: 100) == 29.085)
        // Paused swaps PAUSE for PLAY, and PLAY_PAUSE keeps both on.
        #expect(NowPlayingPlan.commands(for: session).isSuperset(of: [.play, .pause, .togglePlayPause]))
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: mediaState(session), now: 100) == .play)
    }

    @Test func theBufferingSessionGetsTheLongGrace() throws {
        let (_, entry) = try chosen("-buffering")
        #expect(entry.session.state == AndroidPlayback.buffering && entry.session.isPlaying)
        #expect(entry.session.speed == 0 && entry.session.positionMs == 0)
        #expect(MediaRule.grace(for: entry.session) == 25)
        // Media3 reports speed 0 while it buffers: the card's clock stands still.
        #expect(entry.session.playbackRate == 0)
        // The last track has no next.
        #expect(!NowPlayingPlan.commands(for: entry.session).contains(.nextTrack))
        #expect(NowPlayingPlan.commands(for: entry.session).contains(.previousTrack))
    }

    @Test func aTitleWithACommaIsTheWholeDescription() throws {
        let (_, entry) = try chosen("-title-with-comma")
        #expect(entry.session.title == "Tone, Three, Probe Artist, Probe Album")
        #expect(entry.session.artist == "" && entry.session.album == "")
        #expect(entry.session.state == AndroidPlayback.playing)
    }

    @Test func noSessionNoChoice() throws {
        let dump = MediaSessionDump.parse(try MediaDumpFixture.text("-no-session"))
        #expect(dump.entries.isEmpty && dump.chosen == nil)
        #expect(dump.elapsedMs == 99_970)
        #expect(!dump.wasCut)
    }

    @Test func everyGoldenTextCutAtAnyByteNeverTraps() throws {
        for name in ["", "-paused", "-buffering", "-title-with-comma", "-no-session"] {
            let bytes = Array(try MediaDumpFixture.text(name).utf8)
            for end in 0...bytes.count {
                let dump = MediaSessionDump.parse(String(decoding: bytes[0..<end], as: UTF8.self))
                #expect(dump.entries.count <= 1)
            }
        }
    }

    @Test func theGoldenTextCarriesNothingPrivate() throws {
        for name in ["", "-paused", "-buffering", "-title-with-comma", "-no-session"] {
            let text = try MediaDumpFixture.text(name)
            #expect(!text.contains("/Users/") && !text.contains("/Volumes/"))
        }
    }
}
