// SPDX-License-Identifier: GPL-2.0-or-later

#if FEEDBACK_MAIL

import AndariumCore
import CoreGraphics
import Foundation
import ImageIO
import Testing
import UIKit

@testable import Andarium

/// Send feedback's picture of a real guest: the PNG the runtime makes of the
/// display view, against what the view shows and against the guest's own
/// frame. Runs alone with ANDARIUM_CAPTURE_TESTS=1 and
/// ANDARIUM_GUEST_INSTANCE=capture-check, on a Simulator (software GPU) or a
/// Mac (Designed for iPad), with an isolated guest:
///
///     TEST_RUNNER_ANDARIUM_CAPTURE_TESTS=1 TEST_RUNNER_ANDARIUM_GUEST_INSTANCE=capture-check \
///         xcodebuild test -scheme Andarium -destination 'platform=iOS Simulator,id=<udid>' \
///         -only-testing:AndariumTests/GuestCaptureGuestTests
///
/// The runtime's picture is tagged sRGB, has the pixels of the view's
/// drawable, and holds the codes the view shows (the drawHierarchy render that
/// Send feedback made before the runtime made the picture) and, where the
/// view and the guest are the same size, the guest's own codes. The guest
/// keeps moving between captures, so the codes are compared outside the pixels
/// that changed in any of the run's pictures. On a screen whose scale is not
/// the drawable's (an iPhone draws the guest at two pixels a point on a screen
/// of three) UIKit resamples the render it makes at the drawable's scale: the
/// edges of every glyph move by a few codes. The render is then compared as a
/// resampling could differ: every channel of the render lies within one code
/// plus a tenth of the range of the codes the picture holds in the nine by
/// nine pixels around (a flat area: within one code); a hair of pixels may fall
/// outside. The guest's own codes are still compared exactly. Planted faults
/// (a Display P3 frame read as sRGB, a limited range, a block of 30 by 30
/// pixels blanked) are put into the run's own picture, and the comparison must
/// catch each.
/// The main thread keeps running while a capture is made: a 2 ms timer on the
/// main queue is read over each capture's wait, and its longest gap is printed
/// beside an idle one.
@MainActor
struct GuestCaptureGuestTests {
    /// The longest time the main queue goes without running a 2 ms timer, over a stretch of awaits.
    private final class MainQueueHeartbeat {
        private var timer: DispatchSourceTimer?
        private var last = ContinuousClock.now
        private var armed = false
        private var longest = Duration.zero

        init() {
            let timer = DispatchSource.makeTimerSource(queue: .main)
            timer.schedule(deadline: .now(), repeating: .milliseconds(2), leeway: .microseconds(200))
            timer.setEventHandler { [weak self] in MainActor.assumeIsolated { self?.tick() } }
            timer.resume()
            self.timer = timer
        }

        func stop() {
            timer?.cancel()
            timer = nil
        }

        private func tick() {
            let now = ContinuousClock.now
            if armed { longest = max(longest, now - last) }
            last = now
        }

        /// What `body` gave, and the longest gap between the timer's runs while it awaited.
        func during<T>(_ body: () async -> T) async -> (T, Duration) {
            last = .now
            longest = .zero
            armed = true
            let result = await body()
            longest = max(longest, ContinuousClock.now - last)
            armed = false
            return (result, longest)
        }
    }

    private static func milliseconds(_ duration: Duration) -> Double {
        Double(duration.components.seconds) * 1000 + Double(duration.components.attoseconds) / 1e15
    }

    /// Two pictures' pixels as 8-bit sRGB RGBA, however each file is tagged.
    private struct Pixels {
        let width: Int
        let height: Int
        let bytes: [UInt8]

        init?(_ image: CGImage) {
            guard let space = CGColorSpace(name: CGColorSpace.sRGB) else { return nil }
            var buffer = [UInt8](repeating: 0, count: image.width * image.height * 4)
            let drawn = buffer.withUnsafeMutableBytes { raw -> Bool in
                guard let context = CGContext(
                    data: raw.baseAddress, width: image.width, height: image.height, bitsPerComponent: 8,
                    bytesPerRow: image.width * 4, space: space,
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return false }
                context.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
                return true
            }
            guard drawn else { return nil }
            width = image.width
            height = image.height
            bytes = buffer
        }

        init(width: Int, height: Int, bytes: [UInt8]) {
            precondition(bytes.count == width * height * 4)
            self.width = width
            self.height = height
            self.bytes = bytes
        }

        /// Which pixels of `render` hold something a resampling of this picture could not make. UIKit's resampling
        /// reaches four pixels and overshoots an edge by a few hundredths of its height, so every channel of the
        /// render must lie within one code plus a tenth of the window's range of the codes the picture holds in the
        /// `radius` pixels around (a window of one colour: within one code). The window stops at the picture's edge.
        func resampleMismatches(of render: Pixels, radius: Int = 4) -> [Bool] {
            guard render.width == width, render.height == height else {
                return [Bool](repeating: true, count: width * height)
            }
            let (width, height) = (self.width, self.height)
            var low = [UInt8](repeating: 0, count: width * height * 4)
            var high = low
            var mismatched = [Bool](repeating: false, count: width * height)
            bytes.withUnsafeBufferPointer { picture in
                low.withUnsafeMutableBufferPointer { lowest in
                    high.withUnsafeMutableBufferPointer { highest in
                        // The range along each row, then down each column.
                        for y in 0..<height {
                            for x in 0..<width {
                                let (from, to) = (max(0, x - radius), min(width - 1, x + radius))
                                for channel in 0..<3 {
                                    var (smallest, largest) = (UInt8.max, UInt8.min)
                                    for column in from...to {
                                        let code = picture[(y * width + column) * 4 + channel]
                                        smallest = min(smallest, code)
                                        largest = max(largest, code)
                                    }
                                    lowest[(y * width + x) * 4 + channel] = smallest
                                    highest[(y * width + x) * 4 + channel] = largest
                                }
                            }
                        }
                    }
                }
            }
            var windowLow = low
            var windowHigh = high
            low.withUnsafeBufferPointer { lowest in
                high.withUnsafeBufferPointer { highest in
                    windowLow.withUnsafeMutableBufferPointer { outLow in
                        windowHigh.withUnsafeMutableBufferPointer { outHigh in
                            for y in 0..<height {
                                let (from, to) = (max(0, y - radius), min(height - 1, y + radius))
                                for x in 0..<width {
                                    for channel in 0..<3 {
                                        var (smallest, largest) = (UInt8.max, UInt8.min)
                                        for row in from...to {
                                            smallest = min(smallest, lowest[(row * width + x) * 4 + channel])
                                            largest = max(largest, highest[(row * width + x) * 4 + channel])
                                        }
                                        outLow[(y * width + x) * 4 + channel] = smallest
                                        outHigh[(y * width + x) * 4 + channel] = largest
                                    }
                                }
                            }
                        }
                    }
                }
            }
            render.bytes.withUnsafeBufferPointer { drawn in
                for pixel in 0..<(width * height) {
                    for channel in 0..<3 {
                        let at = pixel * 4 + channel
                        let (smallest, largest) = (Int(windowLow[at]), Int(windowHigh[at]))
                        let slack = 1 + (largest - smallest) / 10
                        let seen = Int(drawn[at])
                        if seen < smallest - slack || seen > largest + slack {
                            mismatched[pixel] = true
                            break
                        }
                    }
                }
            }
            return mismatched
        }

        private func image() -> CGImage? {
            guard let space = CGColorSpace(name: CGColorSpace.sRGB),
                let provider = CGDataProvider(data: Data(bytes) as CFData)
            else { return nil }
            return CGImage(
                width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: width * 4,
                space: space, bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent)
        }

        /// The fault of a Display P3 frame whose codes are not converted: this picture's colours written as the
        /// codes of Display P3 and read as sRGB.
        func readAsDisplayP3() -> Pixels? {
            guard let space = CGColorSpace(name: CGColorSpace.displayP3), let image = image() else { return nil }
            var buffer = [UInt8](repeating: 0, count: width * height * 4)
            let drawn = buffer.withUnsafeMutableBytes { raw -> Bool in
                guard
                    let context = CGContext(
                        data: raw.baseAddress, width: width, height: height, bitsPerComponent: 8,
                        bytesPerRow: width * 4, space: space,
                        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
                else { return false }
                context.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
                return true
            }
            return drawn ? Pixels(width: width, height: height, bytes: buffer) : nil
        }

        /// The fault of a limited range: the codes 0...255 squeezed into 16...235.
        func limitedRange() -> Pixels {
            var squeezed = bytes
            for offset in stride(from: 0, to: squeezed.count, by: 4) {
                for channel in 0..<3 {
                    squeezed[offset + channel] = UInt8(16 + (Int(bytes[offset + channel]) * 219 + 127) / 255)
                }
            }
            return Pixels(width: width, height: height, bytes: squeezed)
        }

        /// The fault of a block missing: a square of `side` pixels, where the picture holds the most light outside
        /// `excluded`, made black.
        func blankingBlock(side: Int, excluding excluded: [Bool]) -> Pixels {
            var best = (light: -1, x: 0, y: 0)
            for y in stride(from: 0, through: height - side, by: 10) {
                for x in stride(from: 0, through: width - side, by: 10) {
                    var light = 0
                    for row in y..<(y + side) {
                        for column in x..<(x + side) where !excluded[row * width + column] {
                            let at = (row * width + column) * 4
                            light += Int(bytes[at]) + Int(bytes[at + 1]) + Int(bytes[at + 2])
                        }
                    }
                    if light > best.light { best = (light, x, y) }
                }
            }
            var blanked = bytes
            for row in best.y..<(best.y + side) {
                for column in best.x..<(best.x + side) {
                    let at = (row * width + column) * 4
                    (blanked[at], blanked[at + 1], blanked[at + 2]) = (0, 0, 0)
                }
            }
            return Pixels(width: width, height: height, bytes: blanked)
        }

        /// Which pixels have other codes than `other`'s, by more than `tolerance` in a channel.
        func differs(from other: Pixels, tolerance: Int = 0) -> [Bool] {
            var flags = [Bool](repeating: false, count: width * height)
            for pixel in 0..<(width * height) {
                let at = pixel * 4
                flags[pixel] = (0..<3).contains { abs(Int(bytes[at + $0]) - Int(other.bytes[at + $0])) > tolerance }
            }
            return flags
        }

        var isBlank: Bool {
            guard bytes.count >= 8 else { return true }
            return !stride(from: 4, to: bytes.count, by: 4).contains { offset in
                (0..<3).contains { bytes[offset + $0] != bytes[$0] }
            }
        }
    }

    private func decode(_ png: Data) throws -> (CGImage, Pixels) {
        let source = try #require(CGImageSourceCreateWithData(png as CFData, nil))
        #expect(CGImageSourceGetType(source) as String? == "public.png")
        let image = try #require(CGImageSourceCreateImageAtIndex(source, 0, nil))
        return (image, try #require(Pixels(image)))
    }

    /// What Send feedback made of the view before the runtime made the picture.
    private func viewHierarchyRender(of view: UIView, drawable: CGSize) -> CGImage? {
        let format = UIGraphicsImageRendererFormat()
        format.opaque = true
        format.scale = drawable.width / view.bounds.width
        format.preferredRange = .standard
        var drawn = false
        let image = UIGraphicsImageRenderer(size: view.bounds.size, format: format).image { _ in
            drawn = view.drawHierarchy(in: view.bounds, afterScreenUpdates: false)
        }
        return drawn ? image.cgImage : nil
    }

    /// Where the pixels that differ lie, outside the moving ones: their bounding box, and how many are in each
    /// twentieth of the height, so a failure says which part of the view holds something the picture does not.
    private func whereDiffer(_ flags: [Bool], moving: [Bool], picture: Pixels, view: Pixels) -> String {
        let width = picture.width
        let height = flags.count / max(width, 1)
        var box: (left: Int, top: Int, right: Int, bottom: Int)?
        var bands = [Int](repeating: 0, count: 20)
        var differing = [Int]()
        for pixel in flags.indices where flags[pixel] && !moving[pixel] {
            let (x, y) = (pixel % width, pixel / width)
            box = box.map { (min($0.left, x), min($0.top, y), max($0.right, x), max($0.bottom, y)) } ?? (x, y, x, y)
            bands[min(19, y * 20 / max(height, 1))] += 1
            differing.append(pixel)
        }
        guard let box else { return "none" }
        func codes(_ pixels: Pixels, _ pixel: Int) -> String {
            "\(pixels.bytes[pixel * 4]),\(pixels.bytes[pixel * 4 + 1]),\(pixels.bytes[pixel * 4 + 2])"
        }
        let samples = stride(from: 0, to: differing.count, by: max(1, differing.count / 5)).prefix(5).map {
            "(\(differing[$0] % width),\(differing[$0] / width)) picture \(codes(picture, differing[$0])) view \(codes(view, differing[$0]))"
        }
        return
            "columns \(box.left)...\(box.right), rows \(box.top)...\(box.bottom) of \(width)x\(height); per twentieth of the height \(bands); samples \(samples)"
    }

    /// Which pixels of the view's `render` differ from the `picture` the runtime made: any code, where the screen's
    /// scale is the drawable's; where UIKit resampled the render, the pixels the rule of `resampleMismatches` refuses.
    private static func renderMismatches(picture: Pixels, render: Pixels, resampled: Bool) -> [Bool] {
        guard resampled else { return picture.differs(from: render) }
        return picture.resampleMismatches(of: render)
    }

    @Test(.timeLimit(.minutes(25)))
    func theFeedbackPictureIsTheViewsFrameAtItsDrawablePixelsTaggedSRGB() async throws {
        guard ProcessInfo.processInfo.environment["ANDARIUM_CAPTURE_TESTS"] == "1" else { return }
        try #require(ProcessInfo.processInfo.environment["ANDARIUM_GUEST_INSTANCE"] == "capture-check")
        try await withAndroidGuest { model, _ in
            let runtime = try #require(model.driver as? LiveRuntime)
            let view = try #require(runtime.view)
            // The home screen has drawn and settled.
            try await Task.sleep(for: .seconds(20))
            let drawable = view.drawableSize
            // The render is made at the drawable's scale; on a screen of another scale UIKit resamples it.
            let drawableScale = drawable.width / view.bounds.width
            let resampled = abs(view.traitCollection.displayScale - drawableScale) > 0.01
            let heartbeat = MainQueueHeartbeat()
            defer { heartbeat.stop() }
            let (_, idle) = await heartbeat.during { try? await Task.sleep(for: .seconds(2)) }
            var longestGap = Duration.zero

            // The guest keeps moving between two captures, however still its screen looks. Each round makes the
            // runtime's two pictures and the view's render, then the first picture again. The pixels that changed
            // between any two of the run's pictures are the guest's own motion; outside them the other two must hold
            // the same codes as the picture in some round (a wrong colour, scale or flip would differ in all of them).
            var first: Pixels?
            var moving = [Bool]()
            var againstScanout = [[Bool]]()
            var againstView = [[Bool]]()
            // The first round that had a render: its picture, its render and the picture's file, which a failure
            // is shown from (the comparison of that round is `againstView[0]`).
            var firstPair: (picture: Pixels, render: Pixels, image: CGImage, file: Data)?
            for round in 0..<10 {
                let (madePicture, firstGap) = await heartbeat.during { await runtime.captureGuestDisplay() }
                let made = try #require(madePicture, "the runtime made no picture")
                let (guestPicture, secondGap) = await heartbeat.during {
                    await GuestFrameCapture.picture(geometry: UInt32(KERNARIUM_RUNTIME_CAPTURE_SCANOUT))
                }
                let guest = try #require(guestPicture, "the runtime made no scanout picture")
                let rendered = viewHierarchyRender(of: view, drawable: drawable)
                let (againPicture, thirdGap) = await heartbeat.during { await runtime.captureGuestDisplay() }
                let again = try #require(againPicture, "the runtime made no second picture")
                longestGap = max(longestGap, firstGap, secondGap, thirdGap)

                let (image, presented) = try decode(made)
                let (_, scanout) = try decode(guest)
                let (_, repeated) = try decode(again)
                if round == 0 {
                    print("CAPTURE: drawable \(drawable) picture \(image.width)x\(image.height) scanout \(scanout.width)x\(scanout.height)")
                    #expect(image.colorSpace?.name as String? == CGColorSpace.sRGB as String, "the picture is not tagged sRGB")
                    #expect(image.width == Int(drawable.width) && image.height == Int(drawable.height))
                    first = presented
                    moving = [Bool](repeating: false, count: presented.width * presented.height)
                }
                let base = try #require(first)
                #expect(!presented.isBlank, "the picture is one colour")
                for flags in [presented.differs(from: base), repeated.differs(from: base)] {
                    for pixel in flags.indices where flags[pixel] { moving[pixel] = true }
                }
                if presented.width == scanout.width && presented.height == scanout.height {
                    againstScanout.append(presented.differs(from: scanout))
                }
                if let rendered, let hierarchy = Pixels(rendered), hierarchy.width == presented.width,
                    hierarchy.height == presented.height {
                    againstView.append(
                        Self.renderMismatches(picture: presented, render: hierarchy, resampled: resampled))
                    if firstPair == nil { firstPair = (presented, hierarchy, rendered, made) }
                }
            }
            let movingPixels = moving.reduce(0) { $0 + ($1 ? 1 : 0) }
            // A resampled render differs from the picture only as a resampling does: a hair of pixels (one in ten
            // thousand) may fall outside the rule. A fault the size of a 30 by 30 block is more than that.
            let renderBound = resampled ? moving.count / 10_000 : 0
            func outside(_ flags: [Bool]) -> Int {
                var count = 0
                for pixel in flags.indices where flags[pixel] && !moving[pixel] { count += 1 }
                return count
            }
            let scanouts = againstScanout.map(outside)
            let views = againstView.map(outside)
            print("CAPTURE: \(movingPixels) of \(moving.count) pixels moved; outside them, per round, differ from the scanout \(scanouts) and from the view's render \(views)")
            if let flags = againstView.first, let pair = firstPair, (views.min() ?? .max) > renderBound {
                print(
                    "CAPTURE: the view's render differs from the picture at \(whereDiffer(flags, moving: moving, picture: pair.picture, view: pair.render))"
                )
                // Both pictures stay in the test's temporary directory for a look.
                let folder = FileManager.default.temporaryDirectory
                try? pair.file.write(to: folder.appendingPathComponent("capture-picture.png"))
                try? UIImage(cgImage: pair.image).pngData()?.write(
                    to: folder.appendingPathComponent("capture-view.png"))
                print(
                    "CAPTURE: the first round's pictures are capture-picture.png and capture-view.png in \(folder.path)"
                )
            }
            print("CAPTURE: main queue's longest gap while a capture awaited \(Self.milliseconds(longestGap)) ms, idle \(Self.milliseconds(idle)) ms (a 2 ms timer on the main queue)")
            #expect(longestGap < .milliseconds(500), "a capture held the main thread")
            // The Welcome screen's logo moves, and on a phone it is a larger share of the screen than on an iPad.
            #expect(movingPixels < moving.count / 50, "the guest's screen moved too much to compare")
            #expect(scanouts.min() == 0, "the picture never held the guest's own codes outside the moving pixels")
            print(
                "CAPTURE: the view's render, made at scale \(drawableScale) on a screen of scale \(view.traitCollection.displayScale), is compared \(resampled ? "as a resampling could differ (within 1 code + a tenth of the range of the 9 by 9 pixels around)" : "exactly"), at most \(renderBound) pixels differing"
            )
            #expect(
                (views.min() ?? .max) <= renderBound,
                "the picture never held the view's codes outside the moving pixels")

            // The comparison must fail for a wrong picture. Each fault is put into the first round's picture and
            // compared with that round's render as the rounds were; it must differ in more pixels than allowed.
            if let pair = firstPair {
                var faults: [(name: String, picture: Pixels?)] = []
                faults.append(("Display P3 codes read as sRGB", pair.picture.readAsDisplayP3()))
                faults.append(("limited range (16...235)", pair.picture.limitedRange()))
                faults.append(("a block of 30 by 30 missing", pair.picture.blankingBlock(side: 30, excluding: moving)))
                for fault in faults {
                    let faulty = try #require(fault.picture, "the fault \(fault.name) could not be made")
                    // How many pixels the fault changes by more than the rule's slack, outside the moving ones.
                    let changed = outside(faulty.differs(from: pair.picture, tolerance: 2))
                    let found = outside(
                        Self.renderMismatches(picture: faulty, render: pair.render, resampled: resampled))
                    let without = outside(againstView[0])
                    print(
                        "CAPTURE: planted fault \(fault.name): changes \(changed) pixels by more than 2 codes; the comparison finds \(found) differing (\(without) without it, at most \(renderBound) allowed)"
                    )
                    #expect(
                        changed > 0,
                        "the fault \(fault.name) changes nothing in this screen, so the test cannot catch it here")
                    #expect(found > renderBound, "the comparison does not fail for the fault \(fault.name)")
                }
            }
        }
    }
}

#endif
