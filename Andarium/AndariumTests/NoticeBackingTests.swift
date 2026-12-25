// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The backing and the text of the notices over Android's screen
/// (`Shared/NoticeBacking.swift`): what the modifier chooses, that the words
/// reach 4.5:1 on the card in both appearances and with Increase Contrast, that
/// the prominent buttons of the screen reader card and the busy card, and the
/// busy card's Cancel, do in both appearances, that a scrolling column keeps
/// the cards' shadow in view, and that none of the notices and cards over
/// Android's screen is drawn over glass.
@MainActor
struct NoticeBackingTests {
    @Test func theEdgeIsAHairlineAndOnePointWithIncreaseContrast() {
        #expect(NoticeBacking.edgeWidth(contrast: .standard) == 0.5)
        #expect(NoticeBacking.edgeWidth(contrast: .increased) == 1)
    }

    @Test func theLineUnderATitleIsTheTextColourAtTwoShares() {
        #expect(NoticeBacking.bodyShare(contrast: .standard) == 0.62)
        #expect(NoticeBacking.bodyShare(contrast: .increased) == 0.75)
    }

    // MARK: Contrast

    struct Look: CustomTestStringConvertible, Sendable {
        let style: UIUserInterfaceStyle
        let contrast: UIAccessibilityContrast

        var testDescription: String {
            "\(style == .dark ? "dark" : "light"), \(contrast == .high ? "increased contrast" : "standard contrast")"
        }

        var traits: UITraitCollection {
            UITraitCollection { traits in
                traits.userInterfaceStyle = style
                traits.accessibilityContrast = contrast
                traits.userInterfaceLevel = .base
            }
        }
    }

    static let looks: [Look] = [
        Look(style: .light, contrast: .normal), Look(style: .dark, contrast: .normal),
        Look(style: .light, contrast: .high), Look(style: .dark, contrast: .high),
    ]

    /// WCAG relative luminance of an opaque colour.
    private func luminance(_ components: (r: CGFloat, g: CGFloat, b: CGFloat)) -> Double {
        func linear(_ value: CGFloat) -> Double {
            let c = Double(value)
            return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4)
        }
        return 0.2126 * linear(components.r) + 0.7152 * linear(components.g) + 0.0722 * linear(components.b)
    }

    private func rgb(_ color: UIColor, _ traits: UITraitCollection) -> (r: CGFloat, g: CGFloat, b: CGFloat) {
        var red: CGFloat = 0, green: CGFloat = 0, blue: CGFloat = 0, alpha: CGFloat = 0
        color.resolvedColor(with: traits).getRed(&red, green: &green, blue: &blue, alpha: &alpha)
        return (red, green, blue)
    }

    private func ratio(_ a: Double, _ b: Double) -> Double {
        (max(a, b) + 0.05) / (min(a, b) + 0.05)
    }

    /// The title is the text colour and the line under it the text colour at
    /// its share, over the card's colour, which is what a notice draws behind
    /// its words whatever Android shows.
    @Test(arguments: looks)
    func theTitleAndTheLineUnderItReachFourPointFiveToOneOnTheCard(_ look: Look) {
        let traits = look.traits
        let card = rgb(.secondarySystemGroupedBackground, traits)
        let text = rgb(.label, traits)
        let share = NoticeBacking.bodyShare(contrast: look.contrast == .high ? .increased : .standard)
        let line = (
            r: share * text.r + (1 - share) * card.r, g: share * text.g + (1 - share) * card.g,
            b: share * text.b + (1 - share) * card.b)
        #expect(ratio(luminance(text), luminance(card)) >= 4.5, "the title, \(look.testDescription)")
        #expect(ratio(luminance(line), luminance(card)) >= 4.5, "the line under it, \(look.testDescription)")
    }

    private func blend(_ top: UIColor, alpha: CGFloat, over bottom: UIColor, _ traits: UITraitCollection) -> (r: CGFloat, g: CGFloat, b: CGFloat) {
        let t = rgb(top, traits), b = rgb(bottom, traits)
        return (alpha * t.r + (1 - alpha) * b.r, alpha * t.g + (1 - alpha) * b.g, alpha * t.b + (1 - alpha) * b.b)
    }

    /// The words of a bordered button are 4.5:1 on their own fill. The
    /// system's fill is the accent at a share of its own over the card, about
    /// 30% and, with Increase Contrast in dark mode, about 33%; the test takes
    /// 30% and 40% with Increase Contrast, which are more than it draws, so the
    /// floor holds with room.
    @Test(arguments: looks)
    func theWordsOnABorderedButtonReachFourPointFiveToOneOnTheirFill(_ look: Look) throws {
        let traits = look.traits
        let accent = try #require(UIColor(named: "AccentColor"))
        let share: CGFloat = look.contrast == .high ? 0.4 : 0.3
        let fill = blend(accent, alpha: share, over: .secondarySystemGroupedBackground, traits)
        let words = rgb(NoticeBacking.buttonWords, traits)
        #expect(ratio(luminance(words), luminance(fill)) >= 4.5, "the words, \(look.testDescription)")
        // And on the card itself, where the fill ends.
        #expect(ratio(luminance(words), luminance(rgb(.secondarySystemGroupedBackground, traits))) >= 4.5)
    }

    /// The words on a bordered button are a colour of the asset catalog, beside
    /// the accent they are a shade of, and the shades are the ones measured.
    @Test func theWordsOnABorderedButtonAreTheCatalogsColourInItsTwoShades() throws {
        let named = try #require(UIColor(named: "NoticeButtonWords"), "the asset catalog has no NoticeButtonWords")
        let measured: [(Look, (r: CGFloat, g: CGFloat, b: CGFloat))] = [
            (Look(style: .light, contrast: .normal), (0.04, 0.33, 0.31)),
            (Look(style: .dark, contrast: .normal), (0.50, 0.86, 0.83)),
        ]
        for (look, expected) in measured {
            for color in [named, NoticeBacking.buttonWords] {
                let words = rgb(color, look.traits)
                #expect(abs(words.r - expected.r) < 0.006, "red, \(look.testDescription)")
                #expect(abs(words.g - expected.g) < 0.006, "green, \(look.testDescription)")
                #expect(abs(words.b - expected.b) < 0.006, "blue, \(look.testDescription)")
            }
        }
    }

    /// White words on a prominent button's fill: dark mode uses the notice's
    /// fill, which is 4.5:1 or more (the dark accent is 3.7:1); light mode keeps
    /// the system's, which is the accent.
    @Test func theWhiteWordsOnAProminentButtonReachFourPointFiveToOneInDarkMode() throws {
        let dark = Look(style: .dark, contrast: .normal).traits
        let fill = rgb(NoticeBacking.prominentFill, dark)
        #expect(ratio(luminance((1, 1, 1)), luminance(fill)) >= 4.5)
        let accentInDark = rgb(try #require(UIColor(named: "AccentColor")), dark)
        #expect(ratio(luminance((1, 1, 1)), luminance(accentInDark)) < 4.5, "the system's fill is what needed the change")
        let light = Look(style: .light, contrast: .normal).traits
        #expect(ratio(luminance((1, 1, 1)), luminance(rgb(try #require(UIColor(named: "AccentColor")), light))) >= 4.5)
    }

    // MARK: Drawn

    /// A view as the host window draws it: its pixels, one to the point times
    /// `scale`, in sRGB, the frames of the accessibility elements asked for
    /// (in the same points), and the scroll views in it.
    struct Drawn {
        let width: Int
        let height: Int
        let scale: Int
        fileprivate let bytes: [UInt8]
        let frames: [String: CGRect]
        let scrollViews: Int

        /// The pixel at a point of the view, as 0...255.
        func pixel(x: Int, y: Int) -> (r: Int, g: Int, b: Int) {
            rawPixel(x: x * scale, y: y * scale)
        }

        func rawPixel(x: Int, y: Int) -> (r: Int, g: Int, b: Int) {
            let px = min(max(x, 0), width - 1), py = min(max(y, 0), height - 1)
            let offset = (py * width + px) * 4
            return (Int(bytes[offset]), Int(bytes[offset + 1]), Int(bytes[offset + 2]))
        }

        /// The colour that fills the most pixels among those that are clearly
        /// a colour and not a grey: the fill of a prominent button, on a card
        /// of greys.
        func commonestColour() -> (r: CGFloat, g: CGFloat, b: CGFloat)? {
            var counts: [Int: Int] = [:]
            for index in 0..<(width * height) {
                let r = Int(bytes[index * 4]), g = Int(bytes[index * 4 + 1]), b = Int(bytes[index * 4 + 2])
                let high = max(r, g, b), low = min(r, g, b)
                guard high > 40, Double(high - low) / Double(high) > 0.4 else { continue }
                counts[(r << 16) | (g << 8) | b, default: 0] += 1
            }
            guard let best = counts.max(by: { $0.value < $1.value })?.key else { return nil }
            return (CGFloat(best >> 16 & 255) / 255, CGFloat(best >> 8 & 255) / 255, CGFloat(best & 255) / 255)
        }
    }

    /// `view` drawn in the host window in `style` over white, in a frame of
    /// `width` by `height` where a test gives them, with the frames of the
    /// accessibility elements whose label starts with one of `labels`.
    private func draw(
        _ view: some View, model: AppModel? = nil, style: UIUserInterfaceStyle, width: CGFloat? = nil,
        height: CGFloat? = nil, scale: Int = 1, labels: [String] = []
    ) async throws -> Drawn {
        let lease = try await HostWindow.take()
        let previous = lease.window.overrideUserInterfaceStyle
        defer {
            lease.window.overrideUserInterfaceStyle = previous
            lease.give()
        }
        lease.window.overrideUserInterfaceStyle = style
        let controller = UIHostingController(
            rootView: ZStack(alignment: .topLeading) {
                Color.white.ignoresSafeArea()
                view.environment(model ?? self.model).dynamicTypeSize(.large).frame(width: width, height: height)
            })
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        try await Task.sleep(for: .milliseconds(600))
        controller.view.layoutIfNeeded()

        var frames: [String: CGRect] = [:]
        for node in ScreenTree.nodes(in: controller.view) {
            if let label = node.accessibilityLabel, let wanted = labels.first(where: { label.hasPrefix($0) }) {
                frames[wanted] = controller.view.convert(node.accessibilityFrame, from: lease.window.screen.coordinateSpace)
            }
        }
        func scrolls(_ view: UIView) -> Int {
            (view is UIScrollView ? 1 : 0) + view.subviews.reduce(0) { $0 + scrolls($1) }
        }

        let format = UIGraphicsImageRendererFormat()
        format.scale = CGFloat(scale)
        format.opaque = true
        let bounds = controller.view.bounds
        let image = UIGraphicsImageRenderer(bounds: bounds, format: format).image { _ in
            controller.view.drawHierarchy(in: bounds, afterScreenUpdates: true)
        }
        let cgImage = try #require(image.cgImage)
        let width = cgImage.width, height = cgImage.height
        var bytes = [UInt8](repeating: 0, count: width * height * 4)
        let drew = bytes.withUnsafeMutableBytes { buffer -> Bool in
            guard
                let context = CGContext(
                    data: buffer.baseAddress, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                    space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            else { return false }
            context.draw(cgImage, in: CGRect(x: 0, y: 0, width: width, height: height))
            return true
        }
        try #require(drew, "the window could not be read")
        return Drawn(width: width, height: height, scale: scale, bytes: bytes, frames: frames, scrollViews: scrolls(controller.view))
    }

    private func asFraction(_ pixel: (r: Int, g: Int, b: Int)) -> (r: CGFloat, g: CGFloat, b: CGFloat) {
        (CGFloat(pixel.r) / 255, CGFloat(pixel.g) / 255, CGFloat(pixel.b) / 255)
    }

    // MARK: The cards over a running session

    /// The screen reader card is drawn with the notices' prominent button:
    /// white words on a fill that is 4.5:1 or more in both appearances (the
    /// system's dark accent is 3.7:1), whether it asks, asks again after a
    /// failure or says the system has no screen reader. The fill is read from
    /// the pixels of the card as the window draws it.
    @Test(arguments: [Look(style: .light, contrast: .normal), Look(style: .dark, contrast: .normal)])
    func theWhiteWordsOnTheScreenReaderCardsProminentButtonReachFourPointFiveToOne(_ look: Look) async throws {
        let states: [(name: String, card: ScreenReaderSession.Card, failure: String?)] = [
            ("asking", .ask, nil), ("asking again after a failure", .ask, "Android did not turn it on."),
            ("saying there is none", .unavailable, nil),
        ]
        for state in states {
            let model = self.model
            model.session.reader.cardFailure = state.failure
            let drawn = try await draw(ScreenReaderCard(card: state.card), model: model, style: look.style)
            let fill = try #require(drawn.commonestColour(), "the card draws no button, \(state.name)")
            #expect(
                ratio(luminance((1, 1, 1)), luminance(fill)) >= 4.5,
                "the prominent button, \(state.name), \(look.testDescription): \(fill)")
        }
    }

    private var runningTask: BusyState {
        BusyState(
            title: "Erasing virtual machine", detail: "Deleting everything the virtual machine stored.", progress: 0.4,
            cancel: BusyCancel {}, result: nil)
    }

    /// The busy card's Done and OK are the notices' prominent button: white
    /// words on a fill that is 4.5:1 or more in both appearances (the system's
    /// dark accent is 3.7:1), read from the pixels of the card.
    @Test(arguments: [Look(style: .light, contrast: .normal), Look(style: .dark, contrast: .normal)])
    func theWhiteWordsOnTheBusyCardsProminentButtonReachFourPointFiveToOne(_ look: Look) async throws {
        for style in [BusyResult.Style.success, .failure] {
            var ended = runningTask
            ended.progress = nil
            ended.cancel = nil
            ended.result = BusyResult(style: style, dismiss: BusyCancel {})
            let drawn = try await draw(BusyOverlay(state: ended), style: look.style)
            let fill = try #require(drawn.commonestColour(), "the card draws no button, \(style)")
            #expect(
                ratio(luminance((1, 1, 1)), luminance(fill)) >= 4.5,
                "the prominent button, \(style), \(look.testDescription): \(fill)")
        }
    }

    /// The words on the busy card's Cancel are the notices' bordered-button
    /// words: 4.5:1 or more on the button's own fill (the system's are 3.3:1
    /// in dark mode and 3.9:1 in light mode). The fill is the colour that
    /// covers most of the button in the pixels of the card, and the words the
    /// pixel furthest from it.
    @Test(arguments: [Look(style: .light, contrast: .normal), Look(style: .dark, contrast: .normal)])
    func theWordsOnTheBusyCardsCancelReachFourPointFiveToOneOnItsFill(_ look: Look) async throws {
        let drawn = try await draw(
            BusyOverlay(state: runningTask), style: look.style, scale: 3, labels: ["Cancel"])
        let frame = try #require(
            drawn.frames["Cancel"],
            "Cancel is not an accessibility element: is application accessibility on in this Simulator?")
        let inside = frame.insetBy(dx: 3, dy: 3)
        var counts: [Int: Int] = [:]
        var pixels: [(r: Int, g: Int, b: Int)] = []
        for y in Int(inside.minY) * drawn.scale..<Int(inside.maxY) * drawn.scale {
            for x in Int(inside.minX) * drawn.scale..<Int(inside.maxX) * drawn.scale {
                let pixel = drawn.rawPixel(x: x, y: y)
                pixels.append(pixel)
                counts[(pixel.r << 16) | (pixel.g << 8) | pixel.b, default: 0] += 1
            }
        }
        let common = try #require(counts.max { $0.value < $1.value }?.key, "no button")
        let fill = luminance(asFraction((common >> 16 & 255, common >> 8 & 255, common & 255)))
        let best = pixels.map { ratio(luminance(asFraction($0)), fill) }.max() ?? 0
        #expect(best >= 4.5, "the words on Cancel, \(look.testDescription): \(best)")
    }

    /// The line under the busy card's title is the notices' line colour on the
    /// card: the darkest pixel of its words, in light mode, where the system's
    /// secondary grey is 3.4:1 on white.
    @Test func theLineOnTheBusyCardReachesFourPointFiveToOneOnTheCard() async throws {
        let detail = "Deleting everything the virtual machine stored."
        let state = BusyState(
            title: "Erasing virtual machine", detail: detail, progress: 0.65, cancel: BusyCancel {}, result: nil)
        let drawn = try await draw(BusyOverlay(state: state), style: .light, scale: 3, labels: ["Deleting everything"])
        let frame = try #require(
            drawn.frames["Deleting everything"],
            "the card's line is not an accessibility element: is application accessibility on in this Simulator?")
        let inside = frame.insetBy(dx: 1, dy: 1)
        var darkest = 1.0
        for y in Int(inside.minY) * drawn.scale..<Int(inside.maxY) * drawn.scale {
            for x in Int(inside.minX) * drawn.scale..<Int(inside.maxX) * drawn.scale {
                darkest = min(darkest, luminance(asFraction(drawn.rawPixel(x: x, y: y))))
            }
        }
        #expect(ratio(darkest, luminance(rgb(.secondarySystemGroupedBackground, Look(style: .light, contrast: .normal).traits))) >= 4.5)
    }

    // MARK: The column

    /// A column taller than its room scrolls and clips, so it holds the cards
    /// with the room their shadow needs: beside the widest card and above the
    /// first, the shadow is drawn (the pixels are darker than the white behind),
    /// where a scroll view as wide and as tall as the cards would cut it off.
    @Test func aScrollingColumnKeepsTheShadowOfItsWidestCardAndItsFirstInView() async throws {
        let column = NoticeColumn {
            VStack(spacing: StatsPlacement.noticeGap) {
                ForEach(0..<4, id: \.self) { _ in GraphicsNoticeBanner(dismiss: {}) }
            }
        }
        .padding(.top, 24)
        // The column is 390 points wide at the window's top-left, whatever the window's width is (an
        // iPad's is wider), so the middle and the right edge are the column's, not the window's.
        let columnWidth = 390
        let drawn = try await draw(column, style: .dark, width: CGFloat(columnWidth), height: 224)
        #expect(drawn.scrollViews >= 1, "four notices do not fit 200 points: they scroll")
        // The white behind, far from any card, is white: the shadow is what darkens.
        #expect(drawn.pixel(x: 2, y: 200).r == 255, "the window behind the column is not white")
        // The first card: the first dark pixel down the middle, then across its middle.
        let centre = columnWidth / 2
        let top = try #require((0..<(drawn.height / drawn.scale)).first { drawn.pixel(x: centre, y: $0).r < 80 }, "no card")
        let middle = top + 24
        let left = try #require((0..<centre).first { drawn.pixel(x: $0, y: middle).r < 80 }, "no card edge")
        let right = try #require((centre..<columnWidth).last { drawn.pixel(x: $0, y: middle).r < 80 }, "no card edge")
        #expect(drawn.pixel(x: left - 3, y: middle).r < 253, "no shadow beside the card's left edge")
        #expect(drawn.pixel(x: right + 3, y: middle).r < 253, "no shadow beside the card's right edge")
        #expect(drawn.pixel(x: centre, y: top - 2).r < 254, "no shadow above the first card")
    }

    // MARK: No glass

    /// The classes of the layers glass draws: the layer that copies and blurs
    /// what is behind it, and the shape layers of its rim.
    private func glassLayers(in layer: CALayer, depth: Int = 0) -> Int {
        guard depth < 64 else { return 0 }
        let name = String(describing: type(of: layer))
        var count = name.contains("Backdrop") || name.contains("SDF") ? 1 : 0
        for sublayer in layer.sublayers ?? [] { count += glassLayers(in: sublayer, depth: depth + 1) }
        return count
    }

    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)

    private var model: AppModel {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        return AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
    }

    private var component: AndroidComponent {
        AndroidComponent(packageName: "com.example.comethop", activityClass: "com.example.comethop.MainActivity")!
    }

    /// A request to open an app, made as the model makes one.
    private var request: AppOpenRequest? {
        var state = AppOpenState()
        _ = state.request(
            component, label: "Comet Hop",
            in: AppOpenSituation(
                phase: .running(.normal), plan: .normal, verdict: .allowed(.normal),
                holdsGuestFiles: false, spacePaused: false),
            now: Date())
        return state.pending?.request
    }

    /// The glass layers of `view` drawn in the host window over a plain
    /// screen, once SwiftUI has committed it.
    private func glassLayers(of view: some View) async throws -> Int {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(
            rootView: view.environment(model).dynamicTypeSize(.large).frame(width: 390).background(Color.white))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        try await Task.sleep(for: .milliseconds(600))
        controller.view.layoutIfNeeded()
        return glassLayers(in: controller.view.layer)
    }

    @Test func theCheckSeesGlassWhereThereIsGlass() async throws {
        let glass = try await glassLayers(
            of: Text(verbatim: "Glass").padding(20).glassEffect(.regular, in: .rect(cornerRadius: 22)))
        #expect(glass > 0, "a notice drawn on glass would show a backdrop or shape layer of its glass")
    }

    @Test func aViewWithTheBackingHasNoGlassUnderIt() async throws {
        #expect(try await glassLayers(of: Text(verbatim: "Card").padding(20).noticeBacking()) == 0)
        #expect(try await glassLayers(of: Text(verbatim: "Pill").padding(20).noticeBacking(.capsule)) == 0)
    }

    private func spaceCard(_ pause: SpacePause) -> LowSpaceOverlay {
        LowSpaceOverlay(pause: pause, resume: {}, shutDown: {}, checkAgain: {})
    }

    /// The seven notices and the three cards that are also read over Android's
    /// screen: the one that says Android is paused for want of space, the one
    /// that asks about its screen reader and the one that says a task runs.
    @Test func noNoticeNorCardOverAndroidsScreenIsDrawnOnGlass() async throws {
        let request = try #require(request)
        let running = runningTask
        var ended = running
        ended.progress = nil
        ended.cancel = nil
        ended.result = BusyResult(style: .success, dismiss: BusyCancel {})
        let banner = AppOpenBanner(
            serial: 1, failure: .tookTooLong, label: "Comet Hop", app: component, component: component, shownAt: Date())
        let notices: [(name: String, view: AnyView)] = [
            ("network", AnyView(NetworkNoticeBanner(denial: .wifi, openSettings: {}, dismiss: {}))),
            ("graphics memory", AnyView(GraphicsNoticeBanner(dismiss: {}))),
            ("Android kept to the safe area", AnyView(EdgesNoticeBanner(kind: .keptToSafeArea, dismiss: {}))),
            ("Android may be partly covered", AnyView(EdgesNoticeBanner(kind: .partlyCovered, dismiss: {}))),
            ("heat", AnyView(ThermalNoticeBanner(ask: {}, dismiss: {}))),
            ("camera", AnyView(CameraNoticeBanner(notice: .cameraOff, dismiss: {}))),
            ("camera paused", AnyView(CameraNoticeBanner(notice: .pausedForOtherApps, dismiss: {}))),
            ("location off", AnyView(LocationNoticeBanner(cause: .off, fix: {}, notNow: {}))),
            ("location not allowed", AnyView(LocationNoticeBanner(cause: .notAllowed, fix: {}, notNow: {}))),
            ("location services off", AnyView(LocationNoticeBanner(cause: .servicesOff, fix: {}, notNow: {}))),
            ("location is on", AnyView(LocationOnBanner())),
            ("app opening", AnyView(AppOpenPill(request: request))),
            ("app failing to open", AnyView(AppOpenFailureBanner(banner: banner, retry: {}, dismiss: {}))),
            ("space paused", AnyView(spaceCard(SpacePause(freeBytes: 820 * Limits.bytesPerMiB)))),
            ("space, Android still running", AnyView(spaceCard(SpacePause(freeBytes: 820 * Limits.bytesPerMiB, stage: .notPaused)))),
            ("screen reader, asking", AnyView(ScreenReaderCard(card: .ask))),
            ("screen reader, none", AnyView(ScreenReaderCard(card: .unavailable))),
            ("busy, running", AnyView(BusyOverlay(state: running))),
            ("busy, ended", AnyView(BusyOverlay(state: ended))),
        ]
        for notice in notices {
            #expect(try await glassLayers(of: notice.view) == 0, "the \(notice.name) notice")
        }
    }

    /// In a room wider than the notices (Android turned on a phone, an iPad) the failed-open card is as wide as the
    /// network and graphics memory notices, `NoticeBacking.cardWidth` and its padding: it has no limit of its own.
    @Test func theFailedOpenCardIsAsWideAsTheOtherNoticesInARoomWiderThanTheNotices() {
        let model = model
        let banner = AppOpenBanner(
            serial: 1, failure: .tookTooLong, label: "Comet Hop", app: component, component: component, shownAt: Date())
        let room = CGSize(width: 1000, height: 2000)
        func width(_ view: some View) -> CGFloat {
            UIHostingController(rootView: view.environment(model).dynamicTypeSize(.large)).sizeThatFits(in: room).width
        }
        let notices: [(name: String, width: CGFloat)] = [
            ("network", width(NetworkNoticeBanner(denial: .wifi, openSettings: {}, dismiss: {}))),
            ("graphics memory", width(GraphicsNoticeBanner(dismiss: {}))),
            ("app failing to open", width(AppOpenFailureBanner(banner: banner, retry: {}, dismiss: {}))),
        ]
        let drawn = NoticeBacking.cardWidth + 2 * NoticeColumn<EmptyView>.inset
        for notice in notices {
            #expect(notice.width == drawn, "the \(notice.name) notice is \(notice.width) wide, not \(drawn)")
        }
    }
}
