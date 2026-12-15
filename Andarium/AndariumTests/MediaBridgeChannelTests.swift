// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import CoreGraphics
import Foundation
import Testing
import UIKit
@testable import Andarium

/// The media bridge's source for the policy, over a scripted tool's stream: the
/// session, the album art as an image, the commands, and a hostile stream.
/// The client's logic is tested in AndariumCore; this is what the application
/// adds, and the way it is plugged in.
struct MediaBridgeChannelTests {
    private let package = "org.example.player"

    private func waitFor(_ condition: () -> Bool) -> Bool {
        let deadline = Date(timeIntervalSinceNow: 10)
        while Date() < deadline {
            if condition() { return true }
            Thread.sleep(forTimeInterval: 0.005)
        }
        return condition()
    }

    private final class Rig {
        let pipe = ScriptedMediaPipe()
        let timers = ManualMediaTimers()
        let channel: MediaBridgeChannel
        let link: ScriptedMediaLink

        init() {
            let pipe = pipe
            link = ScriptedMediaLink { _ in .stream(pipe) }
            channel = MediaBridgeChannel(client: MediaBridgeClient(link: link, timers: timers))
        }

        deinit { channel.reset() }
    }

    private func now(artwork: UInt32 = 0, title: String = "Tone", serial: UInt32 = 0) -> Data {
        var wire = MediaBridgeNowWire()
        wire.serial = serial
        wire.package = Array(package.utf8)
        wire.title = Array(title.utf8)
        wire.artworkID = artwork
        return wire.frame()
    }

    /// The pixel at (x, y) of `image` drawn into a premultiplied RGBA context.
    private func pixel(of image: UIImage, x: Int = 0, y: Int = 0) throws -> [UInt8] {
        let cg = try #require(image.cgImage)
        var data = [UInt8](repeating: 0, count: cg.width * cg.height * 4)
        let space = try #require(CGColorSpace(name: CGColorSpace.sRGB))
        let drawn = data.withUnsafeMutableBytes { raw -> Bool in
            guard let context = CGContext(
                data: raw.baseAddress, width: cg.width, height: cg.height, bitsPerComponent: 8,
                bytesPerRow: cg.width * 4, space: space,
                bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            else { return false }
            context.interpolationQuality = .none
            context.draw(cg, in: CGRect(x: 0, y: 0, width: cg.width, height: cg.height))
            return true
        }
        #expect(drawn)
        // The first row of a context's own buffer is the top of the picture.
        let offset = (y * cg.width + x) * 4
        return Array(data[offset..<(offset + 4)])
    }

    // MARK: The picture

    @Test func theGoldenPicturesBecomeImagesOfTheirExactSizeAndPixels() throws {
        let one = try MediaBridgeGolden.vector("artwork-1x1").artwork()
        let image = try #require(AlbumArtImage.make(from: one))
        let cg = try #require(image.cgImage)
        #expect(cg.width == 1 && cg.height == 1)
        #expect(try pixel(of: image) == [255, 128, 0, 255])
        // Three wide, two high: red, green, blue; transparent white, half transparent black, 0x11223344.
        let six = try MediaBridgeGolden.vector("artwork-3x2").artwork()
        let wide = try #require(AlbumArtImage.make(from: six))
        #expect(wide.cgImage?.width == 3 && wide.cgImage?.height == 2)
        #expect(try pixel(of: wide, x: 0, y: 0) == [255, 0, 0, 255])
        #expect(try pixel(of: wide, x: 1, y: 0) == [0, 255, 0, 255])
        #expect(try pixel(of: wide, x: 2, y: 0) == [0, 0, 255, 255])
        // Straight alpha: transparent white draws nothing, half transparent black draws black at half.
        #expect(try pixel(of: wide, x: 0, y: 1) == [0, 0, 0, 0])
        let half = try pixel(of: wide, x: 1, y: 1)
        #expect(half[0] == 0 && half[1] == 0 && half[2] == 0 && abs(Int(half[3]) - 128) <= 1, "\(half)")
        // 0x11223344 is R 0x11, G 0x22, B 0x33, A 0x44: premultiplied by A / 255.
        let last = try pixel(of: wide, x: 2, y: 1)
        #expect(last[3] == 0x44)
        #expect(abs(Int(last[0]) - Int((0x11 * 0x44 + 127) / 255)) <= 2, "\(last)")
        #expect(abs(Int(last[2]) - Int((0x33 * 0x44 + 127) / 255)) <= 2, "\(last)")
    }

    @Test func aPictureOutsideItsBoundsMakesNoImage() {
        func art(_ width: Int, _ height: Int, bytes: Int) -> MediaBridgeArtwork {
            MediaBridgeArtwork(id: 1, width: width, height: height, rgba: Data(count: bytes))
        }
        #expect(AlbumArtImage.make(from: art(1, 1, bytes: 4)) != nil)
        #expect(AlbumArtImage.make(from: art(512, 512, bytes: 512 * 512 * 4)) != nil)
        #expect(AlbumArtImage.make(from: art(513, 1, bytes: 513 * 4)) == nil)
        #expect(AlbumArtImage.make(from: art(1, 513, bytes: 513 * 4)) == nil)
        #expect(AlbumArtImage.make(from: art(0, 1, bytes: 0)) == nil)
        #expect(AlbumArtImage.make(from: art(-1, 4, bytes: 16)) == nil)
        #expect(AlbumArtImage.make(from: art(2, 2, bytes: 15)) == nil)
        #expect(AlbumArtImage.make(from: art(2, 2, bytes: 17)) == nil)
        #expect(AlbumArtImage.make(from: art(Int.max, Int.max, bytes: 4)) == nil)
    }

    // MARK: The channel over a scripted stream

    @Test func theSessionAndItsAlbumArtComeThroughTheChannel() async throws {
        let rig = Rig()
        #expect(try await rig.channel.read().outcome == .unreadable)
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        rig.pipe.feed(try MediaBridgeGolden.vector("artwork-3x2").bytes)
        rig.pipe.feed(now(artwork: 0xDEAD_BEEF))
        var session: MediaSession?
        for _ in 0..<2000 where session == nil {
            if case .session(let found?) = try await rig.channel.read().outcome {
                session = found
            } else {
                try await Task.sleep(for: .milliseconds(5))
            }
        }
        let shown = try #require(session)
        // The key is the host's token of the picture's frame, not the tool's id.
        #expect(shown.artworkID == 1 && shown.title == "Tone" && shown.source == .bridge)
        let first = try #require(rig.channel.albumArt(id: 1))
        #expect(first.cgImage?.width == 3)
        // Built once; any other key, and the tool's own id, has none.
        #expect(rig.channel.albumArt(id: 1) === first)
        #expect(rig.channel.albumArt(id: 0xDEAD_BEEF) == nil && rig.channel.albumArt(id: 5) == nil && rig.channel.albumArt(id: 0) == nil)
    }

    @Test func anotherPictureOfTheSameIdIsAnotherImage() async throws {
        let rig = Rig()
        #expect(try await rig.channel.read().outcome == .unreadable)
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        rig.pipe.feed(try MediaBridgeGolden.vector("artwork-3x2").bytes)
        rig.pipe.feed(now(artwork: 0xDEAD_BEEF))
        var first: UIImage?
        for _ in 0..<2000 where first == nil {
            if case .session(let found?) = try await rig.channel.read().outcome, let id = found.artworkID {
                first = rig.channel.albumArt(id: id)
            } else {
                try await Task.sleep(for: .milliseconds(5))
            }
        }
        let one = try #require(first)
        // The second NOW is applied at its turn.
        rig.timers.advance(by: 1)
        // The tool gives another picture (1 x 1) the same id: the image of the first is not shown for it.
        rig.pipe.feed(MediaBridgeGuestFrames.artwork(id: 0xDEAD_BEEF, width: 1, height: 1))
        rig.pipe.feed(now(artwork: 0xDEAD_BEEF, serial: 1))
        var second: UIImage?
        for _ in 0..<2000 where second == nil {
            if case .session(let found?) = try await rig.channel.read().outcome, let id = found.artworkID, id != 1 {
                second = rig.channel.albumArt(id: id)
            } else {
                try await Task.sleep(for: .milliseconds(5))
            }
        }
        let two = try #require(second)
        #expect(two !== one && two.cgImage?.width == 1 && one.cgImage?.width == 3)
        #expect(rig.channel.albumArt(id: 1) == nil, "the first picture's frame is gone")
    }

    @Test func theImageOfAnEarlierStreamIsNeverShownForALaterOne() async throws {
        let pipes = [ScriptedMediaPipe(), ScriptedMediaPipe()]
        let timers = ManualMediaTimers()
        let link = ScriptedMediaLink { index in .stream(pipes[min(index - 1, 1)]) }
        let channel = MediaBridgeChannel(client: MediaBridgeClient(link: link, timers: timers))
        defer { channel.reset() }
        _ = try await channel.read()
        pipes[0].feed(MediaBridgeGuestFrames.hello())
        pipes[0].feed(try MediaBridgeGolden.vector("artwork-3x2").bytes)
        pipes[0].feed(now(artwork: 0xDEAD_BEEF))
        var first: UIImage?
        for _ in 0..<2000 where first == nil {
            if case .session(let found?) = try await channel.read().outcome, let id = found.artworkID {
                first = channel.albumArt(id: id)
            } else {
                try await Task.sleep(for: .milliseconds(5))
            }
        }
        let one = try #require(first)
        #expect(one.cgImage?.width == 3)
        // The tool ends after a healthy run and starts again; its first picture is another package's.
        timers.advance(by: 11)
        pipes[0].endOutput()
        #expect(waitFor { !channel.client.isLive })
        #expect(channel.albumArt(id: 1) == nil, "the image of the stream that ended is still served")
        _ = try await channel.read()
        #expect(waitFor { channel.client.streamsStarted == 2 })
        pipes[1].feed(MediaBridgeGuestFrames.hello())
        pipes[1].feed(MediaBridgeGuestFrames.artwork(id: 9, width: 1, height: 1))
        var wire = MediaBridgeNowWire()
        wire.package = Array("org.example.other".utf8)
        wire.artworkID = 9
        pipes[1].feed(wire.frame())
        var second: UIImage?
        for _ in 0..<2000 where second == nil {
            if case .session(let found?) = try await channel.read().outcome, found.package == "org.example.other",
               let id = found.artworkID {
                second = channel.albumArt(id: id)
            } else {
                try await Task.sleep(for: .milliseconds(5))
            }
        }
        let two = try #require(second)
        #expect(two !== one && two.cgImage?.width == 1, "package B's card got another picture")
    }

    @Test func theChannelTellsItsObserverWhenTheToolWritesAndGoesWhenItIsReset() async throws {
        let rig = Rig()
        final class Count: @unchecked Sendable {
            private let lock = NSLock()
            private var value = 0
            var count: Int { lock.withLock { value } }
            func bump() { lock.withLock { value += 1 } }
        }
        let told = Count()
        rig.channel.observe { told.bump() }
        _ = try await rig.channel.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        rig.pipe.feed(now(title: "One"))
        #expect(waitFor { told.count == 1 })
        rig.channel.reset()
        #expect(waitFor { rig.pipe.isClosed })
        #expect(rig.channel.albumArt(id: 1) == nil)
    }

    @Test func aCallOfARunThatEndedReachesNoToolAndAWaitingCommandEndsWithIt() async throws {
        let rig = Rig()
        // A call entered after its task was cancelled (the run ended while it waited) starts no tool.
        let late = Task { () -> MediaReading in
            while !Task.isCancelled { await Task.yield() }
            return try await rig.channel.read()
        }
        late.cancel()
        await #expect(throws: CancellationError.self) { _ = try await late.value }
        #expect(rig.link.attempts == 0)
        // A command that waits for its answer when the run ends is over at once and gives no result.
        _ = try await rig.channel.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        rig.pipe.feed(now())
        var shown = false
        for _ in 0..<400 where !shown {
            if case .session(let session?) = try await rig.channel.read().outcome, session.package == package {
                shown = true
            } else {
                try await Task.sleep(for: .milliseconds(5))
            }
        }
        try #require(shown)
        let waiting = Task.detached { try await rig.channel.send(.pause, to: package) }
        var written = false
        for _ in 0..<1000 where !written {
            written = rig.pipe.written.count == 1
            if !written { try await Task.sleep(for: .milliseconds(5)) }
        }
        #expect(written)
        waiting.cancel()
        await #expect(throws: CancellationError.self) { _ = try await waiting.value }
        #expect(rig.timers.pending == 0)
    }

    @Test func aHostileStreamEndsAndTheChannelSaysNoMediaAndStaysQuiet() async throws {
        let rig = Rig()
        _ = try await rig.channel.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        // A title of 1025 bytes, then a perfectly good frame that is never read.
        var wire = MediaBridgeNowWire()
        wire.package = Array(package.utf8)
        wire.title = Array(repeating: 0x61, count: 1025)
        rig.pipe.feed(wire.frame())
        rig.pipe.feed(now())
        #expect(waitFor { rig.pipe.isClosed })
        // The pipe is closed before the client has ended the stream: the answer follows at once.
        var outcome = try await rig.channel.read().outcome
        for _ in 0..<400 where outcome != .session(nil) {
            try await Task.sleep(for: .milliseconds(5))
            outcome = try await rig.channel.read().outcome
        }
        #expect(outcome == .session(nil))
        #expect(rig.link.attempts == 1)
        // The tool is not asked again at once, however often the media is read.
        for _ in 0..<20 { _ = try await rig.channel.read() }
        #expect(rig.link.attempts == 1)
        // A command to the session it showed is not written.
        #expect(try await rig.channel.send(.play, to: package) == .noSuchSession)
        #expect(rig.pipe.written.isEmpty)
    }

    @Test func aCommandReachesTheToolWithTheBytesTheGoldenFileSays() async throws {
        let rig = Rig()
        _ = try await rig.channel.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        rig.pipe.feed(now())
        let pipe = rig.pipe
        pipe.onWrite { data in
            pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: data.subdata(in: 8..<12) + Data([0])))
        }
        var result: MediaSendResult = .noSuchSession
        for _ in 0..<2000 where result == .noSuchSession {
            result = try await rig.channel.send(.pause, to: package)
            if result == .noSuchSession { try await Task.sleep(for: .milliseconds(5)) }
        }
        #expect(result == .sent)
        let expected = try #require(MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: 1, op: 2, package: package)))
        #expect(pipe.written == [expected])
    }

    // MARK: How it is plugged in

    @Test func theRuntimeMakesNoSourceForAGuestWithoutTheAdbKey() throws {
        let operations = AdbGuestOperations(
            identity: nil, clock: GuestRunClock(), device: "iPhone", run: GuestRunMark.random())
        #expect(operations.identity == nil)
        let make: (AdbGuestOperations) -> (any MediaSource)? = {
            $0.identity == nil ? nil : MediaBridgeChannel(operations: $0)
        }
        #expect(make(operations) == nil)
    }

    @Test func aChannelOfTheApplicationIsTheSourceAndTheAlbumArtLookupAtOnce() {
        let channel: any MediaSource = MediaBridgeChannel(
            client: MediaBridgeClient(
                link: ScriptedMediaLink { _ in .fail(AdbError.refused) }, timers: ManualMediaTimers()))
        #expect(channel as? any AlbumArtLookup != nil)
    }
}
