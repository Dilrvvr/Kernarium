// SPDX-License-Identifier: GPL-2.0-or-later
import AVFoundation
import AVKit
import CoreGraphics
import CoreMedia
import CoreVideo
import Foundation
import Testing
@testable import Kernarium

/// The window's callbacks reach the main actor after the work that made them.
/// What a callback does depends on the run and the controller it was made for:
/// a run that ended registers no sink again, a window the policy gave up on is
/// closed, and a controller of another run is not the window that stands.
@MainActor
struct GuestPictureInPictureCallbackTests {
    /// The runtime's side of the mirror: each registration the window makes.
    private final class Sinks {
        var calls: [(registered: Bool, framesPerSecond: UInt32)] = []
        var registrations: Int { calls.filter(\.registered).count }
        var registered: Bool { calls.last?.registered ?? false }
        var rate: UInt32? { calls.last.flatMap { $0.registered ? $0.framesPerSecond : nil } }
    }

    private final class Events: PictureInPictureEvents {
        var takes = true
        var starts = 0
        var failures = 0
        var stops = 0
        func pictureInPictureDidStart() -> Bool {
            starts += 1
            return takes
        }
        func pictureInPictureDidFailToStart() { failures += 1 }
        func pictureInPictureDidStop() { stops += 1 }
    }

    private final class Playback: NSObject, AVPictureInPictureSampleBufferPlaybackDelegate {
        func pictureInPictureController(_ controller: AVPictureInPictureController, setPlaying playing: Bool) {}
        func pictureInPictureControllerTimeRangeForPlayback(_ controller: AVPictureInPictureController) -> CMTimeRange {
            CMTimeRange(start: .negativeInfinity, duration: .positiveInfinity)
        }
        func pictureInPictureControllerIsPlaybackPaused(_ controller: AVPictureInPictureController) -> Bool { false }
        func pictureInPictureController(
            _ controller: AVPictureInPictureController, didTransitionToRenderSize newRenderSize: CMVideoDimensions
        ) {}
        func pictureInPictureController(
            _ controller: AVPictureInPictureController, skipByInterval skipInterval: CMTime,
            completion completionHandler: @escaping @Sendable () -> Void
        ) {
            completionHandler()
        }
    }

    private struct Rig {
        let window: GuestPictureInPicture
        let sinks: Sinks
        let events: Events
        let closed: Closed
    }

    /// The windows the window closed. A controller is compared by identity and
    /// kept out of the expectations: the framework reflects what an expectation
    /// names, and reflecting a controller of AVKit is not safe.
    private final class Closed {
        private var windows: [AVPictureInPictureController] = []
        var count: Int { windows.count }
        func add(_ window: AVPictureInPictureController) { windows.append(window) }
        func isLast(_ window: AVPictureInPictureController) -> Bool { windows.last === window }
    }

    private let playback = Playback()

    private func rig(wanted: Bool = true) -> Rig {
        let sinks = Sinks()
        let closed = Closed()
        let window = GuestPictureInPicture(
            configuration: GuestPictureInPicture.Configuration(logPrefix: "Test: ", mixesWithOthers: true),
            supported: { true },
            register: { sink, _, _, framesPerSecond in
                sinks.calls.append((sink != nil, framesPerSecond))
                return 0
            },
            closeWindow: { closed.add($0) })
        let events = Events()
        window.events = events
        window.wanted = { wanted }
        return Rig(window: window, sinks: sinks, events: events, closed: closed)
    }

    /// A window as iOS hands it to the delegate: a controller of its own.
    private func shown() -> AVPictureInPictureController {
        let source = AVPictureInPictureController.ContentSource(
            sampleBufferDisplayLayer: AVSampleBufferDisplayLayer(), playbackDelegate: playback)
        return AVPictureInPictureController(contentSource: source)
    }

    @Test
    func aStopThatReachesTheMainActorAfterTheRunEndedRegistersNoSinkAgain() throws {
        let rig = rig()
        rig.window.guestRunningChanged(true)
        #expect(rig.sinks.rate == 2)
        let run = rig.window.run
        let controller = try #require(rig.window.currentController)
        // The guest powers off as the window closes: the run-end disarm
        // unregisters the sink, and the stop arrives after it.
        rig.window.guestRunningChanged(false)
        #expect(!rig.sinks.registered)
        let registrations = rig.sinks.registrations
        rig.window.didStop(run: run, controller: controller)
        #expect(rig.sinks.registrations == registrations, "the standby sink was registered again")
        #expect(!rig.sinks.registered)
        // The policy of a run that is over is told nothing either.
        #expect(rig.events.stops == 0)
    }

    @Test
    func aStopOfAnEarlierRunIsNotTheNextRunsStop() throws {
        let rig = rig()
        rig.window.guestRunningChanged(true)
        let earlier = (run: rig.window.run, controller: try #require(rig.window.currentController))
        rig.window.guestRunningChanged(false)
        rig.window.guestRunningChanged(true)
        let registrations = rig.sinks.registrations
        #expect(rig.window.run != earlier.run)
        rig.window.didStop(run: earlier.run, controller: earlier.controller)
        rig.window.didFailToStart(run: earlier.run, controller: earlier.controller)
        rig.window.willStart(run: earlier.run, controller: earlier.controller)
        #expect(rig.events.stops == 0 && rig.events.failures == 0)
        #expect(rig.sinks.registrations == registrations)
        #expect(rig.sinks.rate == 2)
    }

    @Test
    func aStopOfTheWindowThatStandsGoesBackToTheSlowTrickle() throws {
        let rig = rig()
        rig.window.guestRunningChanged(true)
        let run = rig.window.run
        let controller = try #require(rig.window.currentController)
        rig.window.didStart(shown(), run: run, controller: controller)
        #expect(rig.sinks.rate == 15)
        rig.window.didStop(run: run, controller: controller)
        #expect(rig.sinks.rate == 2)
        #expect(rig.events.stops == 1)
    }

    @Test
    func aWindowThatIosShowsAfterThePolicyGaveUpIsClosedAndNotMirrored() throws {
        let rig = rig()
        rig.events.takes = false
        rig.window.guestRunningChanged(true)
        let run = rig.window.run
        let controller = try #require(rig.window.currentController)
        let late = shown()
        rig.window.didStart(late, run: run, controller: controller)
        #expect(rig.events.starts == 1)
        #expect(rig.closed.count == 1 && rig.closed.isLast(late))
        // The frozen guest is not shown at the window's rate.
        #expect(rig.sinks.rate == 2)

        // A window the policy takes is left up.
        let taken = self.rig()
        taken.window.guestRunningChanged(true)
        taken.window.didStart(
            shown(), run: taken.window.run, controller: try #require(taken.window.currentController))
        #expect(taken.closed.count == 0)
        #expect(taken.sinks.rate == 15)
    }

    @Test
    func aWindowOfAnEarlierRunOrAReleasedControllerIsClosedWithoutTellingThePolicy() throws {
        let rig = rig()
        rig.window.guestRunningChanged(true)
        let earlier = (run: rig.window.run, controller: try #require(rig.window.currentController))
        rig.window.guestRunningChanged(false)
        rig.window.guestRunningChanged(true)
        let fromEarlierRun = shown()
        rig.window.didStart(fromEarlierRun, run: earlier.run, controller: earlier.controller)
        #expect(rig.closed.isLast(fromEarlierRun))
        #expect(rig.events.starts == 0)
        #expect(rig.sinks.rate == 2)

        // The choice of the window went away within the run, and its controller with it.
        let released = (run: rig.window.run, controller: try #require(rig.window.currentController))
        rig.window.wanted = { false }
        rig.window.refresh()
        #expect(rig.window.currentController == nil)
        let late = shown()
        rig.window.didStart(late, run: released.run, controller: released.controller)
        #expect(rig.closed.isLast(late))
        #expect(rig.events.starts == 0)
    }

    @Test
    func aChoiceThatComesWhileTheGuestRunsArmsTheWindowAndOneThatGoesLetsGoOfIt() throws {
        // Settings has the row of Home: the choice of the window can change
        // within a run, and the window follows at once.
        var wanted = false
        let rig = rig()
        rig.window.wanted = { wanted }
        rig.window.guestRunningChanged(true)
        #expect(rig.window.currentController == nil)
        #expect(rig.sinks.rate == nil)
        wanted = true
        rig.window.refresh()
        #expect(rig.window.currentController != nil)
        #expect(rig.sinks.rate == 2)
        wanted = false
        rig.window.refresh()
        #expect(rig.window.currentController == nil)
        #expect(!rig.sinks.registered)
    }

    @Test
    func aStopOfAReplacedControllerIsNotTheNewOnesFailureOrStop() throws {
        // Low space lets go of window A; the person resumes, and window B is
        // made. A's stop reaches the main actor during B's wait for iOS.
        var wanted = true
        let rig = rig()
        rig.window.wanted = { wanted }
        rig.window.guestRunningChanged(true)
        let run = rig.window.run
        let a = try #require(rig.window.currentController)
        wanted = false
        rig.window.refresh()
        wanted = true
        rig.window.refresh()
        let b = try #require(rig.window.currentController)
        #expect(a != b)
        rig.window.didStop(run: run, controller: a)
        rig.window.didFailToStart(run: run, controller: a)
        #expect(rig.events.stops == 0 && rig.events.failures == 0, "the policy heard a window it is not waiting on")
        #expect(rig.window.currentController == b)
        #expect(rig.sinks.rate == 2)
        // B's own stop is the policy's to hear.
        rig.window.didStop(run: run, controller: b)
        #expect(rig.events.stops == 1)
    }

    @Test
    func theStopOfAWindowTheRunClosedUnderItsPolicyIsHeardButArmsNothing() throws {
        let rig = rig()
        rig.window.guestRunningChanged(true)
        let run = rig.window.run
        let controller = try #require(rig.window.currentController)
        // The window's choice goes away while the guest runs: the controller is
        // let go of, and its window is closed under the policy that kept it.
        rig.window.wanted = { false }
        rig.window.refresh()
        let registrations = rig.sinks.registrations
        rig.window.didStop(run: run, controller: controller)
        #expect(rig.events.stops == 1)
        #expect(rig.sinks.registrations == registrations)
        #expect(!rig.sinks.registered)
    }

    // MARK: sample format

    /// A buffer as the runtime hands one over: untagged for an sRGB picture, and
    /// tagged as Display P3 with the three attachments the frame tap writes.
    /// `primaries`, `transfer` and `space` say what to tag another picture with.
    private func picture(
        width: Int,
        displayP3: Bool = false,
        primaries: CFString? = nil,
        transfer: CFString? = nil,
        space: CFString? = nil
    ) throws -> CVPixelBuffer {
        var created: CVPixelBuffer?
        CVPixelBufferCreate(
            kCFAllocatorDefault, width, 36, kCVPixelFormatType_32BGRA,
            [kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary, &created)
        let buffer = try #require(created)
        let tags =
            displayP3
            ? (CGColorSpace.displayP3, kCVImageBufferColorPrimaries_P3_D65, kCVImageBufferTransferFunction_sRGB)
            : (space, primaries, transfer)
        if let name = tags.0 {
            let colourSpace = try #require(CGColorSpace(name: name))
            CVBufferSetAttachment(buffer, kCVImageBufferCGColorSpaceKey, colourSpace, .shouldPropagate)
        }
        if let value = tags.1 {
            CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey, value, .shouldPropagate)
        }
        if let value = tags.2 {
            CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey, value, .shouldPropagate)
        }
        return buffer
    }

    /// Whether CoreMedia takes the buffer as a sample of the description, which
    /// is what the layer's feed needs before it can show a frame.
    private func takes(_ format: CMVideoFormatDescription?, _ buffer: CVPixelBuffer) -> Bool {
        guard let format else { return false }
        var timing = CMSampleTimingInfo(
            duration: .invalid, presentationTimeStamp: .zero, decodeTimeStamp: .invalid)
        var sample: CMSampleBuffer?
        return CMSampleBufferCreateReadyWithImageBuffer(
            allocator: kCFAllocatorDefault, imageBuffer: buffer, formatDescription: format,
            sampleTiming: &timing, sampleBufferOut: &sample) == noErr && sample != nil
    }

    @Test
    func aDisplayP3PictureGetsADescriptionThatTakesItAndAnSRGBOneKeepsItsOwn() throws {
        let plain = try picture(width: 64, displayP3: false)
        let wide = try picture(width: 64, displayP3: true)
        let narrow = try picture(width: 32, displayP3: false)
        var cache = PictureInPictureSampleFormat()
        let first = cache.description(for: plain)
        #expect(takes(first, plain))
        // The hazard: a description made of an untagged buffer refuses a tagged one.
        #expect(!takes(first, wide))
        let again = cache.description(for: plain)
        #expect(first != nil && again != nil && first! === again!, "an sRGB picture made the description again")
        let tagged = cache.description(for: wide)
        #expect(takes(tagged, wide), "a Display P3 picture was refused after sRGB ones")
        let taggedAgain = cache.description(for: wide)
        #expect(tagged != nil && taggedAgain != nil && tagged! === taggedAgain!)
        #expect(takes(cache.description(for: plain), plain), "an sRGB picture was refused after Display P3 ones")
        #expect(takes(cache.description(for: narrow), narrow), "a picture of another size was refused")
        cache.reset()
        #expect(takes(cache.description(for: wide), wide), "a Display P3 picture was refused after a reset")
    }

    /// The description follows the values of the attachments, not only whether
    /// a picture has them: a picture tagged with the same primaries and another
    /// transfer function, or only with a colour space, is one CoreMedia refuses
    /// the description of its neighbour for.
    @Test
    func theDescriptionFollowsTheValuesOfTheAttachments() throws {
        let p3 = try picture(width: 64, displayP3: true)
        let linear = try picture(
            width: 64, primaries: kCVImageBufferColorPrimaries_P3_D65,
            transfer: kCVImageBufferTransferFunction_Linear, space: CGColorSpace.displayP3)
        let pq = try picture(
            width: 64, primaries: kCVImageBufferColorPrimaries_P3_D65,
            transfer: kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ)
        let wideGamut = try picture(
            width: 64, primaries: kCVImageBufferColorPrimaries_ITU_R_2020,
            transfer: kCVImageBufferTransferFunction_sRGB)
        let spaceOnly = try picture(width: 64, space: CGColorSpace.sRGB)
        let plain = try picture(width: 64)
        var cache = PictureInPictureSampleFormat()
        let first = cache.description(for: p3)
        #expect(takes(first, p3))
        #expect(!takes(first, linear), "the premise: a description of one transfer function refuses another")
        for (name, buffer) in [
            ("another transfer function", linear), ("no colour space", pq),
            ("other primaries", wideGamut), ("a colour space alone", spaceOnly), ("no tag", plain),
            ("Display P3 again", p3),
        ] {
            let format = cache.description(for: buffer)
            #expect(takes(format, buffer), "a picture with \(name) was refused after another tagging")
            #expect(cache.description(for: buffer) === format, "the description of \(name) was made again")
        }
    }
}
