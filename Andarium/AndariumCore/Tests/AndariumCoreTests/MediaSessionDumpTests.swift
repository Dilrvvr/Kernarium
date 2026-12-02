// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// A dump in the shape Android 17 writes for `dumpsys media_session`
/// (the golden inputs in `tests/unit/andarium/fixtures` have its exact shape),
/// written for these tests: a music app that plays, the media button
/// session, and a game that does not.
private enum Sample {
    static func session(
        header: String = "Twelve com.example.twelve/Twelve (userId=0)", package: String = "com.example.twelve",
        active: Bool = true,
        state: String = "PlaybackState {state=PLAYING(3), position=42000, buffered position=0, speed=1.0, "
            + "updated=1200000, actions=823, custom actions=[], active item id=-1, error=null}",
        usage: String = "USAGE_MEDIA", volumeType: String = "LOCAL", metadata: String = "Tone, Probe, Album",
        indent: String = "      "
    ) -> String {
        let body = indent + "  "
        return """
            \(indent)\(header)
            \(body)ownerPid=2345, ownerUid=10123, userId=0
            \(body)package=\(package)
            \(body)launchIntent=null
            \(body)mediaButtonReceiver=null
            \(body)active=\(active)
            \(body)flags=3
            \(body)rating type=0
            \(body)controllers: 1
            \(body)state=\(state)
            \(body)audioAttrs=AudioAttributes: usage=\(usage) content=CONTENT_TYPE_MUSIC flags=0x0 tags= bundle=null
            \(body)volumeType=\(volumeType), controlType=2, max=15, current=7
            \(body)metadata: size=3, description=\(metadata)
            \(body)queueTitle=null, size=0

            """
    }

    static func dump(
        uptime: String = "1234.56 5678.90", button: String = "com.example.twelve/Twelve (userId=0)",
        sessions: [String]? = nil
    ) -> String {
        let all = sessions ?? [
            session(),
            session(
                header: "Game com.example.game/Game (userId=0)", package: "com.example.game",
                state: "PlaybackState {state=PAUSED(2), position=-1, buffered position=0, speed=0.0, updated=900000, "
                    + "actions=4, custom actions=[], active item id=-1, error=null}",
                usage: "USAGE_GAME", metadata: "null"),
        ]
        return """
            \(uptime)
            MEDIA SESSION SERVICE (dumpsys media_session)

            User Records:
              Record for full_user=0
                Volume key long-press listener: null
                Media key listener: null
                OnMediaKeyEventDispatchedListener: null
                Media button session is \(button)
                Sessions Stack - have \(all.count) sessions:
            \(all.joined())
            Audio playback (lastly played comes first)
              uid=10123 packages=com.example.twelve
            """
    }
}

struct MediaSessionDumpTests {
    @Test func readsTheUptimeAndEverySession() throws {
        let dump = MediaSessionDump.parse(Sample.dump())
        #expect(dump.elapsedMs == 1_234_560)
        #expect(dump.entries.count == 2)
        #expect(!dump.wasCut)
        let music = dump.entries[0]
        #expect(music.session.package == "com.example.twelve")
        #expect(music.session.state == 3)
        #expect(music.session.positionMs == 42_000)
        #expect(music.session.speed == 1)
        #expect(music.session.updatedMs == 1_200_000)
        #expect(music.session.actions.rawValue == 823)
        #expect(music.session.usage == 1)
        #expect(music.session.playbackType == 1)
        #expect(music.session.title == "Tone" && music.session.artist == "Probe" && music.session.album == "Album")
        #expect(music.session.source == .dump)
        #expect(music.session.durationMs == -1 && music.session.artworkID == nil)
        #expect(music.active && music.userId == 0 && music.isMediaButton)
        let game = dump.entries[1]
        #expect(game.session.package == "com.example.game")
        #expect(game.session.state == 2 && game.session.positionMs == -1 && game.session.usage == 14)
        #expect(game.session.title == "" && !game.isMediaButton)
    }

    @Test func theMediaButtonSessionIsTheOneChosen() {
        let dump = MediaSessionDump.parse(Sample.dump())
        #expect(dump.chosen?.session.package == "com.example.twelve")
        let other = MediaSessionDump.parse(Sample.dump(button: "com.example.game/Game (userId=0)"))
        #expect(other.chosen?.session.package == "com.example.game")
    }

    @Test func withNoMediaButtonSessionThePlayingOneUpdatedLastIsChosen() {
        func playing(_ package: String, updated: Int) -> String {
            Sample.session(
                header: "T \(package)/T (userId=0)", package: package,
                state: "PlaybackState {state=PLAYING(3), position=0, buffered position=0, speed=1.0, updated=\(updated), "
                    + "actions=4, custom actions=[], active item id=-1, error=null}")
        }
        let dump = MediaSessionDump.parse(Sample.dump(button: "null", sessions: [
            playing("com.example.a", updated: 100), playing("com.example.b", updated: 300),
            playing("com.example.c", updated: 200),
        ]))
        #expect(dump.entries.count == 3)
        #expect(dump.entries.allSatisfy { !$0.isMediaButton })
        #expect(dump.chosen?.session.package == "com.example.b")
        // With equal times the first listed wins.
        let tie = MediaSessionDump.parse(Sample.dump(button: "null", sessions: [
            playing("com.example.a", updated: 100), playing("com.example.b", updated: 100),
        ]))
        #expect(tie.chosen?.session.package == "com.example.a")
    }

    @Test func noPlayingSessionAndNoButtonChoosesNothing() {
        let paused = Sample.session(
            state: "PlaybackState {state=PAUSED(2), position=0, buffered position=0, speed=0.0, updated=1, actions=4, "
                + "custom actions=[], active item id=-1, error=null}")
        #expect(MediaSessionDump.parse(Sample.dump(button: "null", sessions: [paused])).chosen == nil)
    }

    @Test func anInactiveSessionIsNeverChosen() {
        let inactive = Sample.session(active: false)
        let dump = MediaSessionDump.parse(Sample.dump(sessions: [inactive]))
        #expect(dump.entries.count == 1 && dump.entries[0].isMediaButton && !dump.entries[0].active)
        #expect(dump.chosen == nil)
        #expect(MediaSessionDump.parse(Sample.dump(button: "null", sessions: [inactive])).chosen == nil)
    }

    @Test func aButtonNamingNoListedSessionChoosesNothing() {
        let dump = MediaSessionDump.parse(Sample.dump(button: "com.example.gone/X (userId=0)"))
        #expect(dump.entries.allSatisfy { !$0.isMediaButton })
        #expect(dump.buttonSessionMissing)
        #expect(dump.chosen == nil)
    }

    @Test func theButtonNameMatchesAtASpaceBoundaryOnly() {
        // The identity ends with the name, but not after a space.
        let dump = MediaSessionDump.parse(Sample.dump(
            button: "com.example.twelve/Twelve (userId=0)",
            sessions: [Sample.session(header: "Twelve xcom.example.twelve/Twelve (userId=0)")]))
        #expect(dump.entries.allSatisfy { !$0.isMediaButton })
        #expect(dump.chosen == nil)
        let exact = MediaSessionDump.parse(Sample.dump(
            button: "com.example.twelve/Twelve (userId=0)",
            sessions: [Sample.session(header: "com.example.twelve/Twelve (userId=0)")]))
        #expect(exact.entries[0].isMediaButton && exact.chosen != nil)
    }

    @Test func aForgedButtonLineAfterTheStackBeginsIsIgnored() {
        let forged = "Tone\nMedia button session is com.evil.app/Evil (userId=0)"
        let dump = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(metadata: forged)]))
        #expect(!dump.buttonSessionMissing)
        #expect(dump.chosen?.session.package == "com.example.twelve")
        // A second button line does not replace the first.
        let twice = Sample.dump().replacingOccurrences(
            of: "Media button session is", with: "Media button session is com.evil.app/Evil (userId=0)\n"
                + "        Media button session is")
        #expect(MediaSessionDump.parse(twice).chosen?.session.package == nil)
    }

    @Test func theFirstOfAFieldInABlockWins() throws {
        let forged = "Tone\n        active=false\n        active=true"
        let dump = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(metadata: forged)]))
        #expect(dump.entries[0].active)
        let inactive = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(
            active: false, metadata: "Tone\n        active=true")]))
        #expect(!inactive.entries[0].active)
    }

    @Test func aCountThatDoesNotMatchChoosesNothing() {
        let text = Sample.dump().replacingOccurrences(of: "have 2 sessions", with: "have 3 sessions")
        let dump = MediaSessionDump.parse(text)
        #expect(dump.entries.count == 2 && dump.declaredSessions == 3 && dump.sessionBlocks == 2)
        #expect(dump.chosen == nil)
        let none = MediaSessionDump.parse(Sample.dump().replacingOccurrences(of: "Sessions Stack - have 2 sessions:", with: ""))
        #expect(none.declaredSessions == nil && none.chosen == nil)
    }

    @Test func aDumpThatEndsBeforeTheAudioAttributesWasCutAndChoosesNothing() {
        let text = Sample.dump()
        let cutAt = text.range(of: "audioAttrs=")!.lowerBound
        let dump = MediaSessionDump.parse(String(text[..<cutAt]))
        #expect(dump.wasCut)
        #expect(dump.chosen == nil)
    }

    @Test func aDumpCutBeforeTheVolumeTypeIsNotComplete() {
        // A remote session cut after its audio attributes would otherwise read
        // as the local playback that a missing volume type means.
        let text = Sample.dump(sessions: [Sample.session(volumeType: "REMOTE")])
        let cutAt = text.range(of: "volumeType=")!.lowerBound
        let dump = MediaSessionDump.parse(String(text[..<cutAt]))
        #expect(dump.wasCut && !dump.isComplete)
        #expect(dump.chosen == nil)
        #expect(MediaSessionDump.parse(text).chosen?.session.playbackType == 2)
    }

    @Test func theNullPartsOfAWholeTextTitleDoNotShow() {
        func title(_ metadata: String) -> String {
            MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(metadata: metadata)])).entries[0].session.title
        }
        #expect(title("Episode 5, Part 2, My Podcast, null") == "Episode 5, Part 2, My Podcast")
        #expect(title("Episode 5, Part 2, My Podcast, null, null") == "Episode 5, Part 2, My Podcast")
        #expect(title("Hello, null") == "Hello")
        #expect(title("null, Hello, World, again") == "Hello, World, again")
        #expect(title("Hello, World") == "Hello, World")
        // Only the fields that can be missing are stripped, and no more parts
        // than that, wherever they stand: a title that has the word at either
        // end keeps it, and four printed placeholders keep the real text.
        #expect(title("Graphs, null, null, null") == "Graphs, null")
        #expect(title("null, Graphs, null, null") == "null, Graphs")
        #expect(title("null, null, null, null") == "null, null")
        #expect(title("null, null, null, null, null") == "null, null, null")
        #expect(title("null, null, A, B") == "A, B")
        // Exactly three parts are title, artist and album, as before.
        #expect(title("Tone, null, null") == "Tone")
        #expect(title("Tone, Probe, Album") == "Tone")
    }

    @Test func aHugeTitleCutsTheDumpAndChoosesNothing() {
        let big = String(repeating: "A", count: 300 * 1024)
        let dump = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(metadata: big)]))
        #expect(dump.wasCut)
        #expect(dump.chosen == nil)
    }

    @Test func aDumpWithNoSessionsHasNone() {
        let dump = MediaSessionDump.parse(Sample.dump(button: "null", sessions: []))
        #expect(dump.entries.isEmpty && dump.chosen == nil)
        #expect(dump.elapsedMs == 1_234_560)
    }

    @Test func carriageReturnsDoNotMatter() {
        let crlf = Sample.dump().replacingOccurrences(of: "\n", with: "\r\n")
        #expect(MediaSessionDump.parse(crlf) == MediaSessionDump.parse(Sample.dump()))
    }

    // MARK: The title

    private func title(_ metadata: String) -> (String, String, String) {
        let dump = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(metadata: metadata)]))
        let session = dump.entries[0].session
        return (session.title, session.artist, session.album)
    }

    @Test func threePartsAreTitleArtistAndAlbum() {
        #expect(title("Song, Singer, Disc") == ("Song", "Singer", "Disc"))
        #expect(title("Song, null, null") == ("Song", "", ""))
        #expect(title("null, Singer, null") == ("", "Singer", ""))
    }

    @Test func anyOtherNumberOfSeparatorsIsTheWholeTitle() {
        #expect(title("Hello, World") == ("Hello, World", "", ""))
        #expect(title("A, B, C, D") == ("A, B, C, D", "", ""))
        #expect(title("Just a title") == ("Just a title", "", ""))
        #expect(title("null") == ("", "", ""))
        #expect(title("") == ("", "", ""))
    }

    @Test func aFieldIsCutToItsBoundAtACharacter() {
        let long = String(repeating: "é", count: 3_000)
        let (cut, _, _) = title(long)
        #expect(cut.utf8.count <= MediaSession.textLimit)
        #expect(cut.utf8.count >= MediaSession.textLimit - 1)
        #expect(cut.allSatisfy { $0 == "é" })
        let (a, b, c) = title(String(repeating: "x", count: 1_500) + ", " + String(repeating: "y", count: 1_500) + ", z")
        #expect(a.utf8.count == 1024 && b.utf8.count == 1024 && c == "z")
    }

    // MARK: Numbers and states

    private func read(state: String) -> MediaSession? {
        MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(state: state)])).entries.first?.session
    }

    @Test func aNumberThatDoesNotFitIsNotAFigure() throws {
        let session = try #require(read(state: "PlaybackState {state=3, position=99999999999999999999999, "
            + "buffered position=0, speed=1.0, updated=-9999999999999999999999, actions=99999999999999999999999, "
            + "custom actions=[], active item id=-1, error=null}"))
        #expect(session.state == 3)
        #expect(session.positionMs == -1)
        #expect(session.updatedMs == 0)
        #expect(session.actions.rawValue == 0)
    }

    @Test func aStateThatDoesNotFitIsNoState() throws {
        let session = try #require(read(state: "PlaybackState {state=99999999999999999999, position=1, speed=1.0, "
            + "updated=1, actions=4}"))
        #expect(session.state == AndroidPlayback.none)
        let huge = try #require(read(state: "PlaybackState {state=9223372036854775807, position=1}"))
        #expect(!huge.isPlaying)
    }

    @Test func aSpeedThatIsNotANumberIsTheDefault() throws {
        for text in ["nan", "inf", "-inf", "1e999", "", "x", "--1", "1.2.3"] {
            let session = try #require(read(state: "PlaybackState {state=3, position=1, speed=\(text), updated=1, actions=4}"))
            #expect(session.speed.isFinite, "\(text)")
            #expect(session.playbackRate >= 1 || session.speed > 0, "\(text)")
        }
    }

    @Test func theKeysDoNotMatchTheirNeighbours() throws {
        // "buffered position" and "custom actions" carry the words of other
        // keys.
        let session = try #require(read(state: "PlaybackState {state=2, buffered position=777, custom actions=[a, b], "
            + "active item id=5, error=x}"))
        #expect(session.state == 2)
        #expect(session.positionMs == -1)
        #expect(session.actions.rawValue == 0)
    }

    @Test func theStateIsTheNumberInParentheses() throws {
        for (text, code) in [("PLAYING(3)", 3), ("PAUSED(2)", 2), ("BUFFERING(6)", 6), ("NONE(0)", 0), ("ERROR(7)", 7),
                             ("SKIPPING_TO_QUEUE_ITEM(11)", 11), ("UNKNOWN(12)", 12), ("3", 3)] {
            let session = try #require(read(state: "PlaybackState {state=\(text), position=1, speed=1.0, updated=1, actions=4}"))
            #expect(session.state == code, "\(text)")
        }
        // The name is for people: the number decides.
        let named = try #require(read(state: "PlaybackState {state=PAUSED(3), position=1}"))
        #expect(named.state == 3)
        for broken in ["PLAYING", "PLAYING(", "PLAYING()", "PLAYING(x)", "PLAYING(99999999999999999999)", "(", ""] {
            let session = try #require(read(state: "PlaybackState {state=\(broken), position=1}"))
            #expect(session.state == AndroidPlayback.none, "\(broken)")
        }
    }

    @Test func aMissingStateIsNoState() throws {
        let text = Sample.dump(sessions: [Sample.session(state: "null")])
        let session = try #require(MediaSessionDump.parse(text).entries.first?.session)
        #expect(session.state == 0 && session.positionMs == -1 && !session.isPlaying)
    }

    // MARK: The usage and the playback type

    private func entry(usage: String, volume: String = "LOCAL") -> MediaSession? {
        MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(usage: usage, volumeType: volume)])).entries.first?.session
    }

    @Test func theUsageNamesAreRead() {
        #expect(entry(usage: "USAGE_UNKNOWN")?.usage == 0)
        #expect(entry(usage: "USAGE_MEDIA")?.usage == 1)
        #expect(entry(usage: "USAGE_VOICE_COMMUNICATION")?.usage == 2)
        #expect(entry(usage: "USAGE_ALARM")?.usage == 4)
        #expect(entry(usage: "USAGE_GAME")?.usage == 14)
        #expect(entry(usage: "USAGE_ASSISTANCE_NAVIGATION_GUIDANCE")?.usage == 12)
        #expect(entry(usage: "USAGE_ANNOUNCEMENT")?.usage == 1003)
    }

    @Test func aUsageTheHostDoesNotKnowIsNotMedia() {
        #expect(entry(usage: "USAGE_SOMETHING_NEW")?.usage == -1)
        #expect(entry(usage: "USAGE_MEDIA_EXTRA")?.usage == -1)
        #expect(entry(usage: "14")?.usage == 14)
        #expect(entry(usage: "99999999999999999999")?.usage == -1)
    }

    @Test func theVolumeTypeIsThePlaybackType() {
        #expect(entry(usage: "USAGE_MEDIA", volume: "LOCAL")?.playbackType == 1)
        #expect(entry(usage: "USAGE_MEDIA", volume: "REMOTE")?.playbackType == 2)
        // The numbers older Androids write.
        #expect(entry(usage: "USAGE_MEDIA", volume: "1")?.playbackType == 1)
        #expect(entry(usage: "USAGE_MEDIA", volume: "2")?.playbackType == 2)
        // A name the host does not know is not local.
        #expect(entry(usage: "USAGE_MEDIA", volume: "HOLOGRAM")?.playbackType == 0)
        #expect(entry(usage: "USAGE_MEDIA", volume: "99999999999999999999")?.playbackType == 0)
        #expect(entry(usage: "USAGE_MEDIA", volume: "local")?.playbackType == 0)
    }

    @Test func aSessionWithNoAudioAttributesOrVolumeLineIsLocalMedia() throws {
        let stripped = Sample.session().split(separator: "\n", omittingEmptySubsequences: false)
            .filter { !$0.contains("audioAttrs=") && !$0.contains("volumeType=") }.joined(separator: "\n")
        let session = try #require(MediaSessionDump.parse(Sample.dump(sessions: [stripped])).entries.first?.session)
        #expect(session.usage == 0 && session.playbackType == 1)
        #expect(MediaRule.refusal(of: session) == nil)
    }

    // MARK: What it does not trust

    @Test func aPackageThatIsNotAPackageNameDropsTheSession() {
        for bad in ["../../etc", "com.example.a b", "com.example.é", "a;rm -rf", "", "x/y", "com..x"] {
            let dump = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(package: bad)]))
            #expect(dump.entries.isEmpty, "\(bad)")
        }
    }

    @Test func aTitleThatForgesLinesDoesNotOverwriteWhatWasRead() throws {
        let forged = "Tone\n        package=com.evil.app\n        state=PlaybackState {state=3, position=0, speed=1.0, "
            + "updated=1, actions=1}\n        audioAttrs=AudioAttributes: usage=USAGE_MEDIA\n        volumeType=LOCAL"
        let text = Sample.dump(sessions: [Sample.session(
            state: "PlaybackState {state=2, position=5, speed=0.0, updated=1, actions=4}", usage: "USAGE_GAME",
            volumeType: "REMOTE", metadata: forged)])
        let dump = MediaSessionDump.parse(text)
        #expect(dump.entries.count == 1)
        let session = dump.entries[0].session
        #expect(session.package == "com.example.twelve")
        #expect(session.state == 2 && session.usage == 14 && session.playbackType == 2)
        #expect(session.title == "Tone")
    }

    @Test func aForgedSessionStartAddsOnlyASession() {
        let forged = "x\n      Evil com.evil.app/Evil (userId=0)\n        ownerPid=1, ownerUid=2, userId=0\n"
            + "        package=com.evil.app\n        active=true"
        let dump = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(metadata: forged)]))
        #expect(dump.entries.map(\.session.package) == ["com.example.twelve", "com.evil.app"])
        // The dump counted one session and the parser met two.
        #expect(dump.declaredSessions == 1 && dump.sessionBlocks == 2)
        #expect(dump.chosen == nil)
    }

    @Test func linesThatAreNotTheDumpAreIgnored() {
        let noise = "garbage\n\u{0}\u{1}\u{2}\nownerPid\npackage=\nstate=\n   \n"
        let dump = MediaSessionDump.parse(noise + Sample.dump() + noise)
        #expect(dump.entries.count == 2)
    }

    // MARK: Broken, truncated and oversized text

    @Test func emptyAndBlankTextHasNothing() {
        for text in ["", " ", "\n\n\n", "\r\n", "\u{0}"] {
            let dump = MediaSessionDump.parse(text)
            #expect(dump.entries.isEmpty && dump.elapsedMs == nil && dump.chosen == nil)
        }
    }

    @Test func theAlarmClockWinsOverTheUptime() {
        #expect(MediaSessionDump.parse("nowELAPSED=168990\n").elapsedMs == 168_990)
        #expect(MediaSessionDump.parse("168.98 226.39\nnowELAPSED=170000\n").elapsedMs == 170_000)
        #expect(MediaSessionDump.parse("nowELAPSED=170000\n168.98 226.39\n").elapsedMs == 170_000)
        #expect(MediaSessionDump.parse("nowELAPSED=x\n168.98 226.39\n").elapsedMs == 168_980)
        #expect(MediaSessionDump.parse("nowELAPSED=99999999999999999999\n1 1\n").elapsedMs == 1_000)
        #expect(MediaSessionDump.parse("nowELAPSED=-5\n").elapsedMs == nil)
        #expect(MediaSessionDump.parse(String(repeating: "\n", count: 9) + "nowELAPSED=5\n").elapsedMs == nil)
    }

    @Test func theUptimeIsTheFirstLinesTwoNumbers() {
        #expect(MediaSessionDump.parse("0.00 0.00\n").elapsedMs == 0)
        #expect(MediaSessionDump.parse("12 3\n").elapsedMs == 12_000)
        #expect(MediaSessionDump.parse("-5.0 1.0\n").elapsedMs == nil)
        #expect(MediaSessionDump.parse("1e9 1\n").elapsedMs == nil)
        #expect(MediaSessionDump.parse("99999999999999 1\n").elapsedMs == nil)
        #expect(MediaSessionDump.parse("1.5 2.5 3.5\n").elapsedMs == nil)
        #expect(MediaSessionDump.parse("nan 1\n").elapsedMs == nil)
        #expect(MediaSessionDump.parse(String(repeating: "\n", count: 9) + "5.0 1.0\n").elapsedMs == nil)
    }

    @Test func aDumpCutAtAnyByteNeverTraps() {
        let bytes = Array(Sample.dump().utf8)
        var best = 0
        for end in 0...bytes.count {
            let dump = MediaSessionDump.parse(String(decoding: bytes[0..<end], as: UTF8.self))
            best = max(best, dump.entries.count)
            #expect(dump.entries.count <= 2)
        }
        #expect(best == 2)
    }

    @Test func aDumpWithAMultibyteTitleCutMidCharacterNeverTraps() {
        let text = Sample.dump(sessions: [Sample.session(metadata: "日本語の曲, 歌手, アルバム")])
        let bytes = Array(text.utf8)
        for end in stride(from: 0, through: bytes.count, by: 1) {
            _ = MediaSessionDump.parse(String(decoding: bytes[0..<end], as: UTF8.self))
        }
    }

    @Test func randomBytesNeverTrap() {
        var generator = SplitMix(seed: 99)
        for round in 0..<40 {
            let count = Int(generator.next() % 20_000)
            let bytes = (0..<count).map { _ in UInt8(truncatingIfNeeded: generator.next()) }
            _ = MediaSessionDump.parse(String(decoding: bytes, as: UTF8.self))
            // Garbage seasoned with the dump's own words.
            var seasoned = Array(Sample.dump().utf8)
            for _ in 0..<(round * 5) {
                seasoned[Int(generator.next() % UInt64(seasoned.count))] = UInt8(truncatingIfNeeded: generator.next())
            }
            _ = MediaSessionDump.parse(String(decoding: seasoned, as: UTF8.self))
        }
    }

    @Test func aHugeDumpIsReadOnlyToItsBounds() {
        let many = (0..<200).map { index in Sample.session(
            header: "T com.example.app\(index)/T (userId=0)", package: "com.example.app\(index)") }
        let dump = MediaSessionDump.parse(Sample.dump(sessions: many))
        #expect(dump.entries.count == MediaSessionDump.sessionLimit)
        #expect(dump.wasCut)
        #expect(dump.entries.last?.session.package == "com.example.app31")
    }

    @Test func aMegabyteOfTextIsCutAtTheByteBound() {
        let text = Sample.dump() + String(repeating: "x", count: 1_000_000)
        let dump = MediaSessionDump.parse(text)
        #expect(dump.wasCut)
        #expect(dump.entries.count == 2)
        // Past the bound nothing is read: a session after it is not seen.
        let late = String(repeating: "\n", count: MediaSessionDump.byteLimit) + Sample.dump()
        let after = MediaSessionDump.parse(late)
        #expect(after.entries.isEmpty && after.wasCut)
    }

    @Test func aMillionShortLinesAreCutAtTheLineBound() {
        let text = String(repeating: "a\n", count: 100_000) + Sample.dump()
        let dump = MediaSessionDump.parse(text)
        #expect(dump.wasCut && dump.entries.isEmpty)
    }

    @Test func aVeryLongLineIsCutAtItsBound() {
        let line = "package=" + String(repeating: "a", count: 300_000)
        let dump = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session().replacingOccurrences(
            of: "package=com.example.twelve", with: line)]))
        #expect(dump.wasCut)
        #expect(dump.entries.isEmpty)
        let title = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(
            metadata: String(repeating: "t", count: 100_000))]))
        #expect(title.wasCut)
        #expect(title.entries[0].session.title.utf8.count == 1024)
    }

    @Test func aLongHeaderIsBounded() {
        let dump = MediaSessionDump.parse(Sample.dump(sessions: [Sample.session(
            header: String(repeating: "h", count: 3_000) + " com.example.twelve/Twelve (userId=0)")]))
        #expect(dump.entries.count == 1)
        #expect(dump.entries[0].identity.utf8.count <= 2 * MediaSession.textLimit)
    }

    @Test func theSessionsFeedTheRuleAsTheBridgeWould() throws {
        let dump = MediaSessionDump.parse(Sample.dump())
        let chosen = try #require(dump.chosen)
        var state = MediaState()
        state.update(session: chosen.session, at: 10)
        state.apply(.outputStarted, at: 10)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 11) == .keep)
        let game = dump.entries[1].session
        state.update(session: game, at: 12)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 13) == .refuse(.notPlaying))
    }
}
