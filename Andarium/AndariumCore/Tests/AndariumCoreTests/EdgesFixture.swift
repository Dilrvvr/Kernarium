// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
@testable import AndariumCore

/// The golden vectors of the display edges protocol, which the helper's own
/// test reads too (`tests/unit/andarium/fixtures/edges-golden.txt` says what
/// each line is).
enum EdgesFixture {
    struct Display {
        var name: String
        var width: Int
        var height: Int
        var dpi: Int
    }

    struct Canon {
        var name: String
        var body: String
        var canonical: String
        var digest: String
    }

    /// A body the helper accepts (`shape`) or refuses (`range`) on a display.
    struct Shape {
        var name: String
        var display: String
        var body: String
        var canonical: String
        var digest: String
        /// The cutout string and the dimension values; nil where the row has
        /// none (`-`), and always nil for a refusal.
        var cutout: String?
        var dimensions: String?
        var refusal: String?
    }

    struct Syntax {
        var name: String
        var line: String
        var answer: String
    }

    struct Request {
        var name: String
        var line: String
        var id: String
        var generation: Int
        var mode: String
        var canonical: String
        var digest: String
    }

    struct Answer {
        var name: String
        var id: String
        var generation: String
        var digest: String
        var state: String
        var line: String
    }

    /// A boot value (the kernel argument that tells Android the shape at
    /// boot) and what every reader says of it. `verdict` is `made` (accepted,
    /// and exactly what the host makes from the canonical body and the size),
    /// `accepted`, or `refused:<size|syntax|range>`.
    struct Boot {
        var name: String
        var display: String?
        var value: String
        var width: Int?
        var height: Int?
        var canonical: String?
        var digest: String?
        var verdict: String
    }

    struct Missing: Error { var detail: String }

    /// Every row of the file, read once.
    private struct Rows {
        var displays = [String: Display]()
        var canons = [Canon]()
        var shapes = [Shape]()
        var ranges = [Shape]()
        var syntaxes = [Syntax]()
        var requests = [Request]()
        var answers = [Answer]()
        var boots = [Boot]()
    }

    static var displays: [String: Display] { rows.displays }
    static var canons: [Canon] { rows.canons }
    static var shapes: [Shape] { rows.shapes }
    static var ranges: [Shape] { rows.ranges }
    static var syntaxes: [Syntax] { rows.syntaxes }
    static var requests: [Request] { rows.requests }
    static var answers: [Answer] { rows.answers }
    static var boots: [Boot] { rows.boots }

    private static let rows: Rows = {
        do { return try load() } catch { fatalError("the edges fixture: \(error)") }
    }()

    private static func load() throws -> Rows {
        var rows = Rows()
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/edges-golden.txt")
        let text = try String(contentsOf: url, encoding: .utf8)
        for line in text.split(separator: "\n", omittingEmptySubsequences: true) where !line.hasPrefix("#") {
            let fields = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
            func field(_ index: Int) -> String { fields[index] }
            func value(_ index: Int) -> String? { fields[index] == "-" ? nil : fields[index] }
            switch field(0) {
            case "display":
                rows.displays[field(1)] = Display(
                    name: field(1), width: Int(field(2))!, height: Int(field(3))!, dpi: Int(field(4))!)
            case "canon":
                rows.canons.append(Canon(name: field(1), body: field(2), canonical: field(3), digest: field(4)))
            case "shape":
                rows.shapes.append(Shape(
                    name: field(1), display: field(2), body: field(3), canonical: field(4), digest: field(5),
                    cutout: value(6), dimensions: value(7), refusal: nil))
            case "range":
                rows.ranges.append(Shape(
                    name: field(1), display: field(2), body: field(3), canonical: field(4), digest: field(5),
                    cutout: nil, dimensions: nil, refusal: field(6)))
            case "syntax":
                rows.syntaxes.append(Syntax(name: field(1), line: field(2), answer: field(3)))
            case "request":
                rows.requests.append(Request(
                    name: field(1), line: field(2), id: field(3), generation: Int(field(4))!, mode: field(5),
                    canonical: field(6), digest: field(7)))
            case "answer":
                rows.answers.append(Answer(
                    name: field(1), id: field(2), generation: field(3), digest: field(4), state: field(5), line: field(6)))
            case "boot":
                rows.boots.append(Boot(
                    name: field(1), display: value(2), value: value(3) ?? "", width: value(4).flatMap { Int($0) },
                    height: value(5).flatMap { Int($0) }, canonical: value(6), digest: value(7), verdict: field(8)))
            default:
                throw Missing(detail: "kind \(field(0))")
            }
        }
        return rows
    }
}

/// The helper's refusal of a body on a display (`refused:range`), as the
/// design states it: the oracle the host's shapes are checked against. The
/// fixture's `shape` and `range` rows pin it.
enum EdgesHelperRules {
    struct Display {
        var width: Int
        var height: Int
        var dpi: Int

        /// A guest display `size` large in points at `factor` pixels a point.
        init(points size: CGSize, factor: Double) {
            width = Int((Double(size.width) * factor).rounded(.down))
            height = Int((Double(size.height) * factor).rounded(.down))
            dpi = Int((160 * factor).rounded())
        }

        init(width: Int, height: Int, dpi: Int) {
            self.width = width
            self.height = height
            self.dpi = dpi
        }
    }

    /// Why the helper refuses `body` on `display`; nil where it accepts it.
    static func refusal(of body: EdgesBody, on display: Display) -> String? {
        let w = Double(display.width)
        let h = Double(display.height)
        // A large screen takes corners only, and so does a display that is
        // not taller than it is wide: no long edge has a cutout.
        let large = min(w, h) * 160 >= 600 * Double(display.dpi) || h <= w
        if large, body.top != nil || body.band != nil { return "large screen or long edge" }
        let radiusLimit = min(w, h)
        guard Double(2 * body.topRadius) <= radiusLimit, Double(2 * body.bottomRadius) <= radiusLimit else { return "radius" }
        guard body.padding <= max(body.topRadius, body.bottomRadius) else { return "padding" }
        var bottomDepth = 0.0
        var pieceBottom = 0.0
        if let band = body.band {
            guard band.width >= 1, Double(band.width) <= w, band.height >= 1, Double(16 * band.height) <= h else {
                return "band"
            }
            bottomDepth = Double(band.height)
        }
        if let top = body.top {
            let width = Double(top.width), x = Double(top.x)
            guard top.height >= 1, top.width >= top.height, Double(4 * (top.y + top.height)) <= h else { return "piece" }
            let left: Double
            switch top.anchor {
            case .centre:
                guard 2 * abs(x) + width <= w else { return "piece outside" }
                left = w / 2 + x - width / 2
            case .left:
                guard top.x >= 0, x + width <= w else { return "piece outside" }
                left = x
            case .right:
                guard top.x >= 0, x + width <= w else { return "piece outside" }
                left = w - x - width
            }
            let right = left + width
            let pad = Double(body.padding)
            let touchesLeft = left <= 0
            let touchesRight = right >= w
            if touchesLeft, touchesRight { return "room: both edges" }
            if touchesRight {
                guard left - pad >= w / 2 else { return "room: side" }
            } else if touchesLeft {
                guard w - right - pad >= w / 2 else { return "room: side" }
            } else {
                guard left - pad >= w / 8, w - right - pad >= w / 8 else { return "room: sides" }
            }
            pieceBottom = Double(top.y + top.height)
        } else {
            // With no piece the status bar's content sits between the corners' padding on each side and keeps at
            // least half the width; a display wider than tall turns to a bar as wide as its short side.
            let side = min(w, h)
            guard 2 * (side - 2 * Double(body.padding)) >= side else { return "room: corners" }
        }
        guard 4 * (h - pieceBottom - bottomDepth) >= 3 * h else { return "room: height" }
        return nil
    }
}
