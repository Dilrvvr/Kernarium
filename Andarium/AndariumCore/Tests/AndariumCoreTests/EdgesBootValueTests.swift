// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation
import Testing
@testable import AndariumCore

// The value that tells Android the screen's shape at boot (`EdgesBootValue`)
// against the boot rows of the golden vectors, which the runtime's validator and
// the guest's own test read too.

/// A reader of the boot form, written for these tests alone: the third reader of
/// the grammar, after the runtime's and the guest's. It judges as the file says
/// every reader does: more than 80 bytes is `size`; what is not the grammar is
/// `syntax`; a W or an H outside 1 through 16384 is `range`.
private struct BootReading: Equatable {
    var verdict: String
    var width: Int?
    var height: Int?
    var canonical: String?

    private static let number = "[0-9]{1,5}"
    private static let pattern = "1/(\(number))x(\(number))/(-|(?:[clr]:)?-?\(number)(?:,\(number)){3})/(-|\(number),\(number))/(\(number))/(\(number))/(\(number))"
    nonisolated(unsafe) private static let grammar = try! Regex(pattern)

    init(_ value: String) {
        guard value.utf8.count <= 80 else {
            verdict = "refused:size"
            return
        }
        guard let match = value.wholeMatch(of: Self.grammar), match.output.count == 8 else {
            verdict = "refused:syntax"
            return
        }
        func field(_ index: Int) -> String { String(match.output[index].substring ?? "") }
        func read(_ text: String) -> Int { Int(text)! }
        let w = read(field(1)), h = read(field(2))
        // The canonical text of a body: no leading zeros, no `-0`, no centre anchor.
        var top = field(3)
        if top != "-" {
            var anchor = ""
            if top.dropFirst().first == ":" {
                anchor = String(top.prefix(2)) == "c:" ? "" : String(top.prefix(2))
                top = String(top.dropFirst(2))
            }
            top = anchor + top.split(separator: ",").map { String(read(String($0))) }.joined(separator: ",")
        }
        var band = field(4)
        if band != "-" { band = band.split(separator: ",").map { String(read(String($0))) }.joined(separator: ",") }
        width = w
        height = h
        canonical = "top=\(top) bottom=\(band) rt=\(read(field(5))) rb=\(read(field(6))) pad=\(read(field(7)))"
        verdict = (1...16384).contains(w) && (1...16384).contains(h) ? "accepted" : "refused:range"
    }
}

private func digest(_ canonical: String) -> String {
    SHA256.hash(data: Data(canonical.utf8)).prefix(4).map { String(format: "%02x", $0) }.joined()
}

private func shape(_ text: String) -> EdgesPayload? {
    EdgesBody(parsing: text).map { .shape($0) }
}

struct EdgesBootValueTests {
    @Test func theFixtureHasItsBootRows() {
        #expect(EdgesFixture.boots.count >= 300)
        for verdict in ["made", "accepted", "refused:size", "refused:syntax", "refused:range"] {
            #expect(EdgesFixture.boots.contains { $0.verdict == verdict }, "no row with the verdict \(verdict)")
        }
        // Row names are unique: a reader reports a row by it.
        #expect(Set(EdgesFixture.boots.map(\.name)).count == EdgesFixture.boots.count)
    }

    @Test func theTestsOwnReaderJudgesEveryRowAsTheFileSaysItIsJudged() {
        for row in EdgesFixture.boots {
            let reading = BootReading(row.value)
            let atDisplay = row.display != nil
            switch row.verdict {
            case "made", "accepted":
                #expect(reading.verdict == "accepted", "\(row.name)")
            case "refused:range" where atDisplay:
                // The guest refuses what the display does not take; this reader may accept it.
                #expect(reading.verdict == "accepted" || reading.verdict == "refused:range", "\(row.name)")
            default:
                #expect(reading.verdict == row.verdict, "\(row.name): \(reading.verdict)")
            }
            #expect(reading.width == row.width && reading.height == row.height, "\(row.name)")
            #expect(reading.canonical == row.canonical, "\(row.name)")
        }
    }

    @Test func everyRowsDigestIsTheSha256OfItsCanonicalBody() {
        var checked = 0
        for row in EdgesFixture.boots {
            guard let canonical = row.canonical else {
                #expect(row.digest == nil, "\(row.name)")
                continue
            }
            #expect(row.digest == digest(canonical), "\(row.name)")
            // The digest is the one the host and the helper use for a request with this body.
            if let payload = shape(canonical) {
                #expect(payload.canonical == canonical, "\(row.name)")
                #expect(payload.digest == row.digest, "\(row.name)")
                checked += 1
            } else {
                Issue.record("\(row.name): the canonical body \(canonical) does not parse")
            }
        }
        #expect(checked >= 220)
    }

    /// The host makes exactly the rows marked `made`, from the canonical body and the size.
    @Test func theHostMakesEveryMadeValueFromItsCanonicalBodyAndSize() throws {
        var made = 0
        for row in EdgesFixture.boots where row.verdict == "made" {
            let canonical = try #require(row.canonical, "\(row.name)")
            let payload = try #require(shape(canonical), "\(row.name)")
            let width = try #require(row.width, "\(row.name)")
            let height = try #require(row.height, "\(row.name)")
            #expect(EdgesBootValue.value(for: payload, width: width, height: height) == row.value, "\(row.name)")
            made += 1
        }
        #expect(made > 100)
    }

    /// A value the file calls accepted but does not say the host makes is another spelling of a shape
    /// the host does make: its canonical form is what the host sends.
    @Test func anAcceptedValueTheHostDoesNotMakeHasAMadeSpelling() throws {
        var spelled = 0
        for row in EdgesFixture.boots where row.verdict == "accepted" {
            let canonical = try #require(row.canonical, "\(row.name)")
            let payload = try #require(shape(canonical), "\(row.name)")
            let width = try #require(row.width, "\(row.name)")
            let height = try #require(row.height, "\(row.name)")
            let made = try #require(EdgesBootValue.value(for: payload, width: width, height: height), "\(row.name)")
            #expect(made != row.value, "\(row.name) is the form the host makes")
            #expect(BootReading(made).canonical == canonical, "\(row.name)")
            #expect(BootReading(made).verdict == "accepted", "\(row.name)")
            spelled += 1
        }
        #expect(spelled >= 5)
    }

    @Test func theHostNeverMakesAValueTheGrammarRefusesOrTheDisplayDoesNotTake() throws {
        // Every body of the fixture, at its display's own size: the value is the grammar's, within 70 bytes, and
        // reads back as the body and the size it was made from.
        var checked = 0
        for row in EdgesFixture.shapes + EdgesFixture.ranges {
            guard let payload = shape(row.canonical) else { continue }
            let display = try #require(EdgesFixture.displays[row.display], "\(row.name)")
            let value = try #require(
                EdgesBootValue.value(for: payload, width: display.width, height: display.height), "\(row.name)")
            #expect(value.utf8.count <= EdgesBootValue.maximumBytes, "\(row.name)")
            #expect(!value.contains(" ") && !value.contains("="), "\(row.name)")
            let reading = BootReading(value)
            #expect(reading.verdict == "accepted", "\(row.name): \(value)")
            #expect(reading.canonical == row.canonical, "\(row.name)")
            #expect(reading.width == display.width && reading.height == display.height, "\(row.name)")
            checked += 1
        }
        #expect(checked > 150)
    }

    @Test func theValueOfEveryShapeTheHostMakesIsTheGrammarsAtEveryResolution() throws {
        // The shapes of each device class (`GuestEdgesTests` has their readings) at each resolution: here, the
        // layouts of a few, by the size of the guest display they are made for.
        let bodies: [EdgesBody] = [
            EdgesBody(top: .init(x: 0, y: 28, width: 189, height: 73), band: .init(width: 322, height: 68),
                topRadius: 124, bottomRadius: 124, padding: 37),
            EdgesBody(top: .init(anchor: .right, x: 0, y: 57, width: 135, height: 78), band: .init(width: 372, height: 68),
                topRadius: 118, bottomRadius: 118, padding: 35),
            EdgesBody(top: .init(anchor: .left, x: 12, y: 0, width: 324, height: 67), topRadius: 0, bottomRadius: 0, padding: 0),
            EdgesBody(topRadius: 64, bottomRadius: 64, padding: 19),
            EdgesBody(band: .init(width: 1, height: 1), topRadius: 0, bottomRadius: 0, padding: 0),
        ]
        for body in bodies {
            for (width, height) in [(1, 1), (390, 844), (804, 1748), (1668, 2420), (16384, 16384), (16384, 1), (1, 16384)] {
                let value = try #require(EdgesBootValue.value(for: .shape(body), width: width, height: height))
                let reading = BootReading(value)
                #expect(reading.verdict == "accepted", "\(value)")
                #expect(reading.canonical == body.canonical, "\(value)")
                #expect(reading.width == width && reading.height == height, "\(value)")
            }
        }
    }

    @Test func theLongestValueIsSeventyBytes() throws {
        let body = EdgesBody(
            top: .init(anchor: .right, x: -99999, y: 99999, width: 99999, height: 99999),
            band: .init(width: 99999, height: 99999), topRadius: 99999, bottomRadius: 99999, padding: 99999)
        let value = try #require(EdgesBootValue.value(for: .shape(body), width: 16384, height: 16384))
        #expect(value == "1/16384x16384/r:-99999,99999,99999,99999/99999,99999/99999/99999/99999")
        #expect(value.utf8.count == EdgesBootValue.maximumBytes)
        #expect(EdgesBootValue.maximumDimension == 16384 && EdgesBootValue.version == 1)
    }

    @Test func thereIsNoValueWhereThereIsNothingToTellOrNothingTheGrammarHolds() {
        let body = EdgesBody(topRadius: 64, bottomRadius: 64, padding: 19)
        // `off` is no value: a start that tells nothing passes none.
        #expect(EdgesBootValue.value(for: .off, width: 804, height: 1748) == nil)
        for (width, height) in [(0, 1748), (804, 0), (-804, 1748), (804, -1), (16385, 1748), (804, 16385), (100000, 1748)] {
            #expect(EdgesBootValue.value(for: .shape(body), width: width, height: height) == nil, "\(width)x\(height)")
        }
        // A number of six digits, or a negative number where only x may be one, is no body of the grammar.
        let piece = EdgesBody.Top(x: 0, y: 28, width: 189, height: 73)
        for broken: EdgesBody in [
            EdgesBody(top: .init(x: 100000, y: 28, width: 189, height: 73), topRadius: 1, bottomRadius: 1, padding: 1),
            EdgesBody(top: .init(x: -100000, y: 28, width: 189, height: 73), topRadius: 1, bottomRadius: 1, padding: 1),
            EdgesBody(top: .init(x: 0, y: -1, width: 189, height: 73), topRadius: 1, bottomRadius: 1, padding: 1),
            EdgesBody(top: .init(x: 0, y: 100000, width: 189, height: 73), topRadius: 1, bottomRadius: 1, padding: 1),
            EdgesBody(top: .init(x: 0, y: 28, width: -189, height: 73), topRadius: 1, bottomRadius: 1, padding: 1),
            EdgesBody(top: .init(x: 0, y: 28, width: 189, height: 100000), topRadius: 1, bottomRadius: 1, padding: 1),
            EdgesBody(top: piece, band: .init(width: -1, height: 1), topRadius: 1, bottomRadius: 1, padding: 1),
            EdgesBody(top: piece, band: .init(width: 1, height: 100000), topRadius: 1, bottomRadius: 1, padding: 1),
            EdgesBody(top: piece, topRadius: -1, bottomRadius: 1, padding: 1),
            EdgesBody(top: piece, topRadius: 1, bottomRadius: 100000, padding: 1),
            EdgesBody(top: piece, topRadius: 1, bottomRadius: 1, padding: -1),
        ] {
            #expect(EdgesBootValue.value(for: .shape(broken), width: 804, height: 1748) == nil, "\(broken.canonical)")
        }
        // The smallest and the largest sides that are values.
        #expect(EdgesBootValue.value(for: .shape(body), width: 1, height: 1) == "1/1x1/-/-/64/64/19")
        #expect(EdgesBootValue.value(for: .shape(body), width: 16384, height: 16384) == "1/16384x16384/-/-/64/64/19")
    }
}
