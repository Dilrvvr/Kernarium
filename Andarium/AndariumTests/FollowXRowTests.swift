// SPDX-License-Identifier: GPL-2.0-or-later

#if FOLLOW_X

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The Follow developer on X row of Info, as the application draws it and
/// VoiceOver reads it, in the build the arrangement makes: a Debug build
/// made with `FOLLOW_X_HANDLE=example_handle` on the xcodebuild line (a run
/// without it does not build these tests), whose logo is the glyph the tests
/// draw. The system's `openURL` is replaced, so nothing opens and no real
/// profile address is in any test. SwiftUI publishes its accessibility
/// elements only while application accessibility is on (the Simulator
/// preference `ApplicationAccessibilityEnabled`, as `Kernarium/scripts/
/// run-ios-simulator-tests.sh` sets it), so a run without it fails with
/// that said.
@MainActor
@Suite(.serialized)
struct FollowXRowTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private static let label = "Follow developer on X"

    /// What the replaced `openURL` was asked to open.
    @MainActor private final class Opener {
        var urls: [URL] = []
    }

    private func model(handle: String? = "example_handle") -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.followXHandle = { handle }
        return model
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    private func nodes(in node: NSObject) -> [NSObject] { ScreenTree.nodes(in: node) }

    private func labels(in root: UIView) -> [String] { nodes(in: root).compactMap(\.accessibilityLabel) }

    /// Info on the application's window, with `openURL` replaced by `opener`.
    private func hostInfo(_ model: AppModel, opener: Opener, in lease: HostWindow.Lease) -> UIHostingController<some View> {
        let view = InfoSheet(page: nil)
            .environment(model)
            .environment(\.openURL, OpenURLAction { url in
                opener.urls.append(url)
                return .handled
            })
            .frame(width: 440, height: 1100)
        let controller = UIHostingController(rootView: view)
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        return controller
    }

    /// Waits for Info to be drawn (its title is there), then reports the row.
    private func row(in root: UIView) async throws -> NSObject? {
        let drawn = await eventually {
            root.setNeedsLayout()
            root.layoutIfNeeded()
            return labels(in: root).contains("Project on GitHub")
        }
        try #require(drawn, "Info was not drawn; is ApplicationAccessibilityEnabled on? \(labels(in: root))")
        return nodes(in: root).first { $0.accessibilityLabel == Self.label }
    }

    // MARK: The row

    @Test func theRowIsALinkThatVoiceOverReadsAsTheTitleWithTheNameWhereTheLogoIs() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = hostInfo(model(), opener: Opener(), in: lease)
        let row = try #require(try await row(in: controller.view), "\(labels(in: controller.view))")
        #expect(row.accessibilityTraits.contains(.link))
        #expect(row.accessibilityLabel == Self.label)
        #expect(row.accessibilityLabel == FollowXWords.accessibilityLabel)
        // The tile's logo and the arrow are decoration: neither is read on its own.
        let spoken = labels(in: controller.view)
        #expect(!spoken.contains("XLogo") && !spoken.contains("arrow.up.right") && !spoken.contains("Up Right"),
                "\(spoken)")
        #expect(Set(spoken.filter { $0.contains("X") && $0.contains("Follow") }).count == 1, "\(spoken)")
    }

    @Test func aTapOpensTheProfileAddressThroughTheSystemAndNothingElse() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let opener = Opener()
        let controller = hostInfo(model(), opener: opener, in: lease)
        let row = try #require(try await row(in: controller.view))
        // Nothing is kept about a tap.
        let before = UserDefaults.standard.dictionaryRepresentation().keys.sorted()
        let rowsBefore = labels(in: controller.view).filter { $0 == Self.label }.count
        #expect(row.accessibilityActivate())
        #expect(await eventually { !opener.urls.isEmpty })
        #expect(opener.urls.map(\.absoluteString) == ["https://x.com/example_handle"])
        #expect(opener.urls.first == FollowXProfile.handle.flatMap { FollowXProfile.url(handle: $0) })
        #expect(opener.urls.first?.query == nil && opener.urls.first?.fragment == nil)
        #expect(UserDefaults.standard.dictionaryRepresentation().keys.sorted() == before)
        // The row stays where it was: no badge, no changed text, no second row.
        #expect(labels(in: controller.view).filter { $0 == Self.label }.count == rowsBefore)
    }

    @Test func theRowSitsWithTheOtherOutwardLinksAndAfterTheSystemInfo() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = hostInfo(model(), opener: Opener(), in: lease)
        _ = try await row(in: controller.view)
        let spoken = labels(in: controller.view)
        let github = try #require(spoken.firstIndex(of: "Project on GitHub"), "\(spoken)")
        let follow = try #require(spoken.firstIndex(of: Self.label), "\(spoken)")
        let acknowledgements = try #require(spoken.firstIndex(of: "Acknowledgements"), "\(spoken)")
        #expect(github < follow && follow < acknowledgements, "\(spoken)")
    }

    @Test func withoutAHandleThereIsNoRow() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = hostInfo(model(handle: nil), opener: Opener(), in: lease)
        #expect(try await row(in: controller.view) == nil)
        #expect(model(handle: nil).followXProfile == nil)
    }

    @Test func aHandleThatIsNoHandleLeavesNoRowAndNoAddress() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        for handle in ["", "has space", "https://x.com/example_handle", String(repeating: "a", count: 16)] {
            let model = model(handle: handle)
            #expect(model.followXProfile == nil, "\(handle)")
        }
        let controller = hostInfo(model(handle: "has space"), opener: Opener(), in: lease)
        #expect(try await row(in: controller.view) == nil)
    }

    // MARK: The build

    @Test func theBuildNamesTheArrangedHandleAndTheModelReadsIt() {
        #expect(Bundle.main.object(forInfoDictionaryKey: FollowXProfile.key) as? String == "example_handle")
        #expect(FollowXProfile.handle == "example_handle")
        let live = AppModel(
            guest: nil, host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        #expect(live.followXProfile?.absoluteString == "https://x.com/example_handle")
    }

    // MARK: The logo

    @Test func theLogoIsATemplateImageDrawnAtTheTextSizeOnItsProportions() throws {
        let source = try #require(UIImage(named: FollowXLogo.assetName), "the build has no logo asset")
        #expect(source.size.width > 0 && source.size.height > 0)
        for height in [12.0, 16.0, 30.0] {
            let image = try #require(FollowXLogo.inlineImage(height: height, scale: 3))
            #expect(image.renderingMode == .alwaysTemplate, "it takes the colour of the text around it")
            #expect(abs(image.size.height - height) < 0.001)
            // The bitmap is whole pixels, so the width is the logo's to within one.
            let ratio = source.size.width / source.size.height
            #expect(abs(image.size.width - height * ratio) <= 1.0 / 3 + 0.001, "proportions are the logo's")
            #expect(image.scale == 3)
        }
        #expect(FollowXLogo.inlineImage(height: 0, scale: 3) == nil)
    }

    // MARK: The drawing

    /// Where a drawing has ink, and how much of its bounds the ink fills. The
    /// logo, and the stand-in cross the tests draw in its place, are shapes; a
    /// drawing that fills all its bounds is a plain rectangle, which is what
    /// the row showed in place of the logo.
    private struct Ink {
        let columns: ClosedRange<Int>
        let rows: ClosedRange<Int>
        let filled: Int
        /// How many different rows of ink the bounds hold: a rectangle has one.
        let distinctRows: Int
        var width: Int { columns.count }
        var height: Int { rows.count }
        var fill: Double { Double(filled) / Double(width * height) }

        /// `nil` when nothing is ink. `isInk` is asked of every pixel of the
        /// bitmap, by column and row, within `region`.
        init?(width: Int, height: Int, region: ClosedRange<Int>? = nil, isInk: (Int, Int) -> Bool) {
            let allowed = region ?? 0...max(0, width - 1)
            var xs: [Int] = []
            var ys: [Int] = []
            var count = 0
            for y in 0..<height {
                for x in allowed where isInk(x, y) {
                    xs.append(x)
                    ys.append(y)
                    count += 1
                }
            }
            guard let minX = xs.min(), let maxX = xs.max(), let minY = ys.min(), let maxY = ys.max() else { return nil }
            let spanX = minX...maxX
            let spanY = minY...maxY
            columns = spanX
            rows = spanY
            filled = count
            distinctRows = Set(spanY.map { y in spanX.map { isInk($0, y) } }).count
        }
    }

    /// The pixels of `image` as 8-bit RGBA, premultiplied, on a bitmap of the
    /// image's own pixel size.
    private func bitmap(of image: UIImage) throws -> (width: Int, height: Int, rgba: [UInt8]) {
        let cgImage = try #require(image.cgImage)
        let width = cgImage.width
        let height = cgImage.height
        var rgba = [UInt8](repeating: 0, count: width * height * 4)
        let drawn = rgba.withUnsafeMutableBytes { bytes -> Bool in
            guard
                let context = CGContext(
                    data: bytes.baseAddress, width: width, height: height, bitsPerComponent: 8,
                    bytesPerRow: width * 4, space: CGColorSpace(name: CGColorSpace.sRGB)!,
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            else { return false }
            context.draw(cgImage, in: CGRect(x: 0, y: 0, width: width, height: height))
            return true
        }
        try #require(drawn, "no bitmap to read the drawing in")
        return (width, height, rgba)
    }

    /// The ink of `image`: the pixels `isInk` accepts, given red, green, blue
    /// and alpha as 0...255 (premultiplied).
    private func inkIn(
        _ image: UIImage, region: ClosedRange<Int>? = nil, _ isInk: (_ r: Int, _ g: Int, _ b: Int, _ a: Int) -> Bool
    ) throws -> Ink? {
        let (width, height, rgba) = try bitmap(of: image)
        return Ink(width: width, height: height, region: region) { x, y in
            let at = (y * width + x) * 4
            return isInk(Int(rgba[at]), Int(rgba[at + 1]), Int(rgba[at + 2]), Int(rgba[at + 3]))
        }
    }

    /// A shape, however thin its strokes: it leaves most of its bounds bare and
    /// changes from row to row. A filled rectangle does neither.
    private func expectAShape(_ ink: Ink?, _ what: String, sourceLocation: SourceLocation = #_sourceLocation) throws {
        let ink = try #require(ink, "\(what) draws nothing", sourceLocation: sourceLocation)
        #expect(ink.fill > 0.05, "\(what) is a speck: \(ink.fill)", sourceLocation: sourceLocation)
        #expect(
            ink.fill < 0.7, "\(what) fills its bounds like a rectangle: \(ink.fill)", sourceLocation: sourceLocation)
        #expect(
            ink.distinctRows >= 5, "\(what) has \(ink.distinctRows) different rows: a rectangle",
            sourceLocation: sourceLocation)
    }

    @Test func aFilledRectangleIsWhatTheMeasureRefuses() throws {
        let side = 48.0
        let format = UIGraphicsImageRendererFormat()
        format.scale = 3
        let square = UIGraphicsImageRenderer(size: CGSize(width: side, height: side), format: format).image { context in
            UIColor.white.setFill()
            context.fill(CGRect(x: 6, y: 6, width: side - 12, height: side - 12))
        }
        let ink = try #require(try inkIn(square) { _, _, _, a in a >= 128 })
        #expect(ink.fill > 0.95 && ink.distinctRows == 1, "\(ink.fill) \(ink.distinctRows)")
        #expect(ink.width == 108 && ink.height == 108, "\(ink.width) x \(ink.height)")
    }

    @Test func theLogoIsDrawnAsAShapeAtEverySize() throws {
        for height in [12.0, 16.0, 30.0, 64.0] {
            let image = try #require(FollowXLogo.inlineImage(height: height, scale: 3))
            let ink = try inkIn(image) { _, _, _, a in a >= 128 }
            try expectAShape(ink, "the logo at \(height) points")
            // It fills the drawing's height and most of its width, so it is
            // not a speck in a blank bitmap.
            let drawn = try bitmap(of: image)
            if let ink {
                #expect(Double(ink.height) >= 0.75 * Double(drawn.height), "\(ink.height) of \(drawn.height)")
                #expect(Double(ink.width) >= 0.75 * Double(drawn.width), "\(ink.width) of \(drawn.width)")
            }
        }
    }

    @Test func theTileShowsTheLogoWhiteAsAShapeOnTheAccent() throws {
        let renderer = ImageRenderer(
            content: IconTile(asset: FollowXLogo.assetName).environment(\.colorScheme, .light))
        renderer.scale = 3
        let tile = try #require(renderer.uiImage, "the tile was not drawn")
        let (width, height, _) = try bitmap(of: tile)
        #expect(width == 90 && height == 90, "\(width) x \(height)")
        // White on the accent: a pixel of a tile is the accent's blue unless it is the logo's.
        let ink = try inkIn(tile) { r, g, b, a in a >= 250 && min(r, g, b) >= 200 }
        try expectAShape(ink, "the logo in the tile")
        if let ink {
            #expect(
                ink.width >= 36 && ink.width <= 60 && ink.height >= 36 && ink.height <= 60,
                "\(ink.width) x \(ink.height)")
        }
    }

    @Test func theTitleShowsTheLogoAsAShapeInTheColourOfTheText() throws {
        let renderer = ImageRenderer(
            content: FollowXTitle()
                .foregroundStyle(Color(red: 1, green: 0, blue: 0))
                .environment(\.dynamicTypeSize, .large)
                .environment(\.layoutDirection, .leftToRight)
                .fixedSize())
        renderer.scale = 3
        let title = try #require(renderer.uiImage, "the title was not drawn")
        let isRed: (Int, Int, Int, Int) -> Bool = { r, g, _, a in a >= 128 && r >= 128 && g < 64 }
        let all = try #require(try inkIn(title, isRed), "the title draws nothing")
        // The text ends in the logo, which is as wide as the title draws it.
        let logo = try #require(FollowXLogo.inlineImage(height: 12, scale: 3))
        let logoColumns = Int((logo.size.width * 3).rounded())
        let region = max(all.columns.lowerBound, all.columns.upperBound - logoColumns + 1)...all.columns.upperBound
        try expectAShape(try inkIn(title, region: region, isRed), "the logo in the title")
        #expect(all.width > logoColumns * 3, "the title is the logo alone: \(all.width) columns")
    }

    @Test(.disabled(if: ProcessInfo.processInfo.isiOSAppOnMac, "an iPad app on a Mac draws text at one size whatever the content size category"))
    func theLogoGrowsWithTheTextSize() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        func titleWidth(_ size: DynamicTypeSize) async throws -> CGFloat {
            let controller = UIHostingController(
                rootView: FollowXTitle().environment(\.dynamicTypeSize, size).fixedSize())
            // The title's own width: the window's safe area (the strip a folding
            // iPhone keeps for its camera) is no part of it.
            controller.safeAreaRegions = []
            lease.window.rootViewController = controller
            controller.view.layoutIfNeeded()
            return controller.sizeThatFits(in: CGSize(width: 2000, height: 2000)).width
        }
        let small = try await titleWidth(.xSmall)
        let large = try await titleWidth(.xxxLarge)
        #expect(large > small * 1.5, "\(small) -> \(large)")
    }

    @Test func theTitleReadsWithTheLogoInsteadOfTheWordInEveryLanguage() throws {
        let languages = ["en", "ja", "zh-Hans", "zh-Hant", "es", "ar"]
        var seen: Set<String> = []
        for language in languages {
            let path = try #require(Bundle.main.path(forResource: language, ofType: "lproj"), "\(language)")
            let bundle = try #require(Bundle(path: path))
            // English is the key itself: the catalog's source language compiles no table of its own.
            let value = bundle.localizedString(forKey: "Follow developer on %@", value: nil, table: "FollowX")
            #expect(value.contains("%@") && !value.contains("X"), "\(language): \(value)")
            seen.insert(value)
            // The language puts the logo where it puts the name, with no space between it and CJK text.
            if ["ja", "zh-Hans", "zh-Hant"].contains(language) {
                #expect(!value.contains(" "), "\(language): \(value)")
            }
        }
        #expect(seen.count == languages.count, "a language shows another's text")
    }
}

#endif
