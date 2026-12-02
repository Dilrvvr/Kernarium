// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import CoreGraphics
import Foundation
import Testing

/// What the Android framework reports of the display's cutout (`dumpsys display`), compared with the
/// request the host sent, by the rule the helper verifies by (design 1.6, step 9): an actual bound contains the
/// required pixel bounds, may reach at most 2 px beyond them on a side, and an edge without a piece has empty
/// bounds. `EdgesGuestTests` read a real guest's output; the parser and the rule are tested here against lines
/// in the framework's own `toString` format, whose order is the pinned release's:
/// `DisplayCutout{insets=Rect(..) waterfall=Insets{..} boundingRect={Bounds=[..]} cutoutPathParserInfo={..}
/// sideOverrides=..}` (`frameworks/base/core/java/android/view/DisplayCutout.java`, `toString`).
struct EdgesMeasuredBounds: Equatable {
    /// The display's size in pixels, from the `real W x H` of its `DisplayInfo`, and its rotation.
    var display: CGSize
    var rotation: Int
    /// The safe insets the cutout leaves: left, top, right, bottom.
    var insets: [Int]
    /// The waterfall's insets, which come between the two: left, top, right, bottom.
    var waterfall: [Int]
    /// The bounding rects, as `DisplayCutout.getBoundingRects` orders them: left, top, right, bottom. An empty
    /// rect is nil.
    var bounds: [CGRect?]

    /// The first display's cutout in a `dumpsys display` output, or nil where it has none or the output is not
    /// in the format this reads.
    static func parse(dumpsys text: String) -> EdgesMeasuredBounds? {
        guard let size = firstMatch(#"real (\d+) x (\d+)"#, in: text), size.count == 2,
              let rotation = firstMatch(#"rotation (\d+)"#, in: text)?.first
        else { return nil }
        let display = CGSize(width: size[0], height: size[1])
        let pattern = #"DisplayCutout\{insets=Rect\((-?\d+), (-?\d+) - (-?\d+), (-?\d+)\) "#
            + #"waterfall=Insets\{left=(-?\d+), top=(-?\d+), right=(-?\d+), bottom=(-?\d+)\} "#
            + #"boundingRect=\{Bounds=\[([^\]]*)\]"#
        guard let regex = try? NSRegularExpression(pattern: pattern),
              let match = regex.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
              match.numberOfRanges == 10,
              let list = Range(match.range(at: 9), in: text)
        else { return nil }
        let numbers = integers(of: match, in: text)
        guard numbers.count == 8 else { return nil }
        let insets = Array(numbers[0..<4]), waterfall = Array(numbers[4..<8])
        let listText = String(text[list])
        let rects = try? NSRegularExpression(pattern: #"Rect\((-?\d+), (-?\d+) - (-?\d+), (-?\d+)\)"#)
        let found = rects?.matches(in: listText, range: NSRange(listText.startIndex..., in: listText)) ?? []
        let bounds: [CGRect?] = found.map { rect in
            let numbers = integers(of: rect, in: listText)
            guard numbers.count == 4, numbers[2] > numbers[0], numbers[3] > numbers[1] else { return nil }
            return CGRect(
                x: numbers[0], y: numbers[1], width: numbers[2] - numbers[0], height: numbers[3] - numbers[1])
        }
        guard bounds.count == 4 else { return nil }
        return EdgesMeasuredBounds(
            display: display, rotation: Int(rotation), insets: insets, waterfall: waterfall, bounds: bounds)
    }

    /// The integers of a match's capture groups, up to the first group that is not one.
    private static func integers(of match: NSTextCheckingResult, in text: String) -> [Int] {
        var numbers: [Int] = []
        for index in 1..<match.numberOfRanges {
            guard let range = Range(match.range(at: index), in: text), let number = Int(text[range]) else { break }
            numbers.append(number)
        }
        return numbers
    }

    private static func firstMatch(_ pattern: String, in text: String) -> [Int]? {
        guard let regex = try? NSRegularExpression(pattern: pattern),
              let match = regex.firstMatch(in: text, range: NSRange(text.startIndex..., in: text))
        else { return nil }
        return integers(of: match, in: text)
    }

    /// The pixel bounds `body` requires, at rotation 0 on a display of `display` pixels: the top piece and the
    /// bottom band, each rounded outward to whole pixels.
    static func required(_ body: EdgesBody, on display: CGSize) -> (top: CGRect?, bottom: CGRect?) {
        var top: CGRect?
        if let piece = body.top {
            let width = display.width
            let left: Double
            switch piece.anchor {
            case .centre: left = width / 2 + Double(piece.x) - Double(piece.width) / 2
            case .left: left = Double(piece.x)
            case .right: left = width - Double(piece.x) - Double(piece.width)
            }
            let x0 = left.rounded(.down), x1 = (left + Double(piece.width)).rounded(.up)
            top = CGRect(x: x0, y: Double(piece.y), width: x1 - x0, height: Double(piece.height))
        }
        var bottom: CGRect?
        if let band = body.band {
            let left = (display.width - Double(band.width)) / 2
            let x0 = left.rounded(.down), x1 = (left + Double(band.width)).rounded(.up)
            bottom = CGRect(x: x0, y: display.height - Double(band.height), width: x1 - x0, height: Double(band.height))
        }
        return (top, bottom)
    }

    /// What differs from the rule, in words; empty where `body` is what the framework reports.
    func problems(against body: EdgesBody?) -> [String] {
        guard rotation == 0 else { return ["the display is at rotation \(rotation), and the request is for rotation 0"] }
        var problems: [String] = []
        if waterfall != [0, 0, 0, 0] { problems.append("waterfall insets \(waterfall) where the request has none") }
        let required: (top: CGRect?, bottom: CGRect?) = body.map { Self.required($0, on: display) } ?? (nil, nil)
        let slack: CGFloat = 2
        func check(_ name: String, actual: CGRect?, required: CGRect?, inset: Int, requiredInset: Int) {
            guard let required else {
                if let actual { problems.append("\(name): bounds \(actual) where the request has no piece") }
                if inset != 0 { problems.append("\(name): inset \(inset) where the request has no piece") }
                return
            }
            guard let actual else {
                problems.append("\(name): empty bounds, the request requires \(required)")
                return
            }
            let contains = actual.minX <= required.minX && actual.minY <= required.minY && actual.maxX >= required.maxX
                && actual.maxY >= required.maxY
            if !contains { problems.append("\(name): bounds \(actual) do not contain \(required)") }
            let excess = max(
                required.minX - actual.minX, required.minY - actual.minY, actual.maxX - required.maxX,
                actual.maxY - required.maxY)
            if excess > slack { problems.append("\(name): bounds \(actual) reach \(excess) px beyond \(required)") }
            if inset < requiredInset || inset > requiredInset + Int(slack) {
                problems.append("\(name): inset \(inset), the request gives \(requiredInset)")
            }
        }
        check("top", actual: bounds[1], required: required.top, inset: insets[1], requiredInset: Int(required.top?.maxY ?? 0))
        check(
            "bottom", actual: bounds[3], required: required.bottom, inset: insets[3],
            requiredInset: Int(body?.band?.height ?? 0))
        if let left = bounds[0] { problems.append("left: bounds \(left) where the request has no piece") }
        if let right = bounds[2] { problems.append("right: bounds \(right) where the request has no piece") }
        return problems
    }
}

@Suite struct EdgesMeasuredBoundsTests {
    private static func output(
        width: Int = 1080, height: Int = 2400, rotation: Int = 0, insets: String = "0, 100 - 0, 0",
        waterfall: String = "left=0, top=0, right=0, bottom=0",
        rects: [String] = ["0, 0 - 0, 0", "460, 40 - 620, 100", "0, 0 - 0, 0", "0, 0 - 0, 0"]
    ) -> String {
        let list = rects.map { "Rect(\($0))" }.joined(separator: ", ")
        return """
            Display Devices: size=1
            DisplayDeviceInfo{"Built-in Screen"}
            mBaseDisplayInfo=DisplayInfo{"Built-in Screen", displayId 0, real \(width) x \(height), largest app \(width) x \(height), \
            rotation \(rotation), density 420, cutout DisplayCutout{insets=Rect(\(insets)) waterfall=Insets{\(waterfall)} \
            boundingRect={Bounds=[\(list)]} cutoutPathParserInfo={CutoutPathParserInfo{displayWidth=\(width) \
            displayHeight=\(height) physicalDisplayWidth=\(width) physicalDisplayHeight=\(height) density={2.625} \
            cutoutSpec={} rotation={\(rotation)} scale={1.0} physicalPixelDisplaySizeRatio={1.0}}} sideOverrides={}}}
            """
    }

    private static let island = EdgesBody(
        top: .init(x: 0, y: 40, width: 160, height: 60), band: nil, topRadius: 120, bottomRadius: 120, padding: 35)

    @Test func theFrameworksOwnLineParses() throws {
        let measured = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output()))
        #expect(measured.display == CGSize(width: 1080, height: 2400) && measured.rotation == 0)
        #expect(measured.insets == [0, 100, 0, 0] && measured.waterfall == [0, 0, 0, 0])
        #expect(measured.bounds[1] == CGRect(x: 460, y: 40, width: 160, height: 60))
        #expect(measured.bounds[0] == nil && measured.bounds[2] == nil && measured.bounds[3] == nil)
        #expect(EdgesMeasuredBounds.parse(dumpsys: "nothing of the kind") == nil)
        #expect(EdgesMeasuredBounds.parse(dumpsys: Self.output().replacingOccurrences(of: "cutout DisplayCutout", with: "cutout null")) == nil)
    }

    /// The pinned release's order is insets, waterfall, boundingRect; a line in another order is not read, and
    /// the same bounds in it are found.
    @Test func theOrderIsThePinnedReleasesAndAnotherIsNotRead() throws {
        let line = Self.output()
        #expect(line.contains("insets=Rect(0, 100 - 0, 0) waterfall=Insets{left=0, top=0, right=0, bottom=0} boundingRect={Bounds="))
        #expect(EdgesMeasuredBounds.parse(dumpsys: line) != nil)
        let other = line.replacingOccurrences(
            of: "waterfall=Insets{left=0, top=0, right=0, bottom=0} boundingRect={Bounds=[Rect(0, 0 - 0, 0), Rect(460, 40 - 620, 100), Rect(0, 0 - 0, 0), Rect(0, 0 - 0, 0)]}",
            with: "boundingRect={Bounds=[Rect(0, 0 - 0, 0), Rect(460, 40 - 620, 100), Rect(0, 0 - 0, 0), Rect(0, 0 - 0, 0)]} waterfall=Insets{left=0, top=0, right=0, bottom=0}")
        #expect(other != line && EdgesMeasuredBounds.parse(dumpsys: other) == nil)
    }

    @Test func aWaterfallTheRequestDoesNotHaveIsAProblem() throws {
        let measured = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(waterfall: "left=3, top=0, right=0, bottom=0")))
        #expect(measured.waterfall == [3, 0, 0, 0])
        #expect(!measured.problems(against: Self.island).isEmpty)
    }

    @Test func theRequestsBoundsPass() throws {
        let measured = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output()))
        #expect(measured.problems(against: Self.island) == [])
    }

    @Test func aBoundThatFallsShortOrIsShiftedFails() throws {
        let short = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(rects: ["0, 0 - 0, 0", "461, 40 - 620, 100", "0, 0 - 0, 0", "0, 0 - 0, 0"])))
        #expect(!short.problems(against: Self.island).isEmpty, "a pixel short on the left")
        let shifted = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(rects: ["0, 0 - 0, 0", "461, 40 - 621, 100", "0, 0 - 0, 0", "0, 0 - 0, 0"])))
        #expect(!shifted.problems(against: Self.island).isEmpty, "the same size, a pixel to the side")
    }

    @Test func twoPixelsOfExcessPassAndThreeFail() throws {
        let two = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(insets: "0, 102 - 0, 0", rects: ["0, 0 - 0, 0", "458, 40 - 622, 102", "0, 0 - 0, 0", "0, 0 - 0, 0"])))
        #expect(two.problems(against: Self.island) == [])
        let three = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(rects: ["0, 0 - 0, 0", "457, 40 - 620, 100", "0, 0 - 0, 0", "0, 0 - 0, 0"])))
        #expect(!three.problems(against: Self.island).isEmpty)
    }

    @Test func anEdgeWithoutAPieceMustBeEmpty() throws {
        let measured = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(rects: ["0, 0 - 0, 0", "460, 40 - 620, 100", "0, 0 - 0, 0", "400, 2300 - 680, 2400"])))
        #expect(!measured.problems(against: Self.island).isEmpty)
        let none = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(insets: "0, 0 - 0, 0", rects: ["0, 0 - 0, 0", "0, 0 - 0, 0", "0, 0 - 0, 0", "0, 0 - 0, 0"])))
        #expect(none.problems(against: EdgesBody(topRadius: 0, bottomRadius: 0, padding: 0)) == [])
        #expect(!none.problems(against: Self.island).isEmpty, "a piece that is not there")
    }

    @Test func theBandIsTheBottomBoundAndACornerAnchoredPieceIsFromItsEdge() throws {
        let body = EdgesBody(
            top: .init(anchor: .right, x: 100, y: 30, width: 150, height: 50), band: .init(width: 432, height: 90),
            topRadius: 100, bottomRadius: 100, padding: 30)
        let required = EdgesMeasuredBounds.required(body, on: CGSize(width: 1080, height: 2400))
        #expect(required.top == CGRect(x: 830, y: 30, width: 150, height: 50))
        #expect(required.bottom == CGRect(x: 324, y: 2310, width: 432, height: 90))
        let measured = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(
            insets: "0, 80 - 0, 90",
            rects: ["0, 0 - 0, 0", "830, 30 - 980, 80", "0, 0 - 0, 0", "324, 2310 - 756, 2400"])))
        #expect(measured.problems(against: body) == [])
    }

    @Test func aRotatedDisplayIsReportedNotCompared() throws {
        let measured = try #require(EdgesMeasuredBounds.parse(dumpsys: Self.output(rotation: 1)))
        #expect(measured.problems(against: Self.island).count == 1)
    }
}
