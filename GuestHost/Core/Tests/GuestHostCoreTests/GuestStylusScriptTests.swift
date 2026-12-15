// SPDX-License-Identifier: GPL-2.0-or-later

#if DEBUG
import Foundation
import Testing

@testable import GuestHostCore

private func steps(_ text: String) throws -> [GuestStylusScript.Step] {
    switch GuestStylusScript.parse(text) {
    case .success(let script): return script.steps
    case .failure(let failure): throw failure
    }
}

private func failure(_ text: String) -> GuestStylusScript.Failure? {
    if case .failure(let failure) = GuestStylusScript.parse(text) { return failure }
    return nil
}

struct GuestStylusScriptParseTests {
    @Test func commentsAndBlankLinesAreSkipped() throws {
        let parsed = try steps("""
            # a hover
            0 pen hover 100 200   # at the top

            10 mark here # not this
            """)
        #expect(parsed.count == 2)
        #expect(parsed[1] == .init(milliseconds: 10, command: .mark("here")))
    }

    @Test func aHoverHasItsPoseAndNoForce() throws {
        let parsed = try steps("5.5 pen hover 100 200 alt=45 az=90 dist=0.25")
        guard case .hover(let pose) = parsed[0].command else {
            Issue.record("not a hover")
            return
        }
        #expect(parsed[0].milliseconds == 5.5)
        #expect(pose.x == 100 && pose.y == 200 && pose.inside)
        #expect(abs(pose.altitude - .pi / 4) < 1e-9)
        #expect(abs(pose.azimuthX) < 1e-9 && abs(pose.azimuthY - 1) < 1e-9)
        #expect(pose.distance == 0.25 && pose.force == 0 && pose.maximumForce == 0)
    }

    @Test func aTouchHasHalfForceUpright() throws {
        let parsed = try steps("0 pen down 1 2")
        guard case .down(let pose) = parsed[0].command else {
            Issue.record("not a down")
            return
        }
        #expect(pose.force / pose.maximumForce == 0.5)
        #expect(pose.altitude == .pi / 2 && pose.azimuthX == 1 && pose.azimuthY == 0)
    }

    @Test func forceNoneIsAPencilThatCannotTell() throws {
        guard case .move(let pose) = try steps("0 pen move 1 2 force=none")[0].command else {
            Issue.record("not a move")
            return
        }
        #expect(pose.maximumForce == 0)
    }

    @Test func aPositionOffTheDisplayIsClampedAndOutside() throws {
        guard case .move(let pose) = try steps("0 pen move -5 40000")[0].command else {
            Issue.record("not a move")
            return
        }
        #expect(pose.x == 0 && pose.y == 32767 && !pose.inside)
        guard case .move(let edge) = try steps("0 pen move 32767 0")[0].command else {
            Issue.record("not a move")
            return
        }
        #expect(edge.inside)
    }

    @Test func countStepsRunFromHereToThereAtTheRate() throws {
        let parsed = try steps("100 pen move 0 0 to=300,600 count=4 hz=1000")
        #expect(parsed.map(\.milliseconds) == [100, 101, 102, 103])
        let xs = parsed.compactMap { step -> Double? in
            if case .move(let pose) = step.command { return pose.x }
            return nil
        }
        #expect(xs == [0, 100, 200, 300])
    }

    @Test func withoutARateTheSamplesFallAtOneTime() throws {
        let parsed = try steps("7 pen hover 0 0 to=10,0 count=3")
        #expect(parsed.map(\.milliseconds) == [7, 7, 7])
    }

    @Test func aDownRunIsOneBeginningAndMoves() throws {
        let parsed = try steps("0 pen down 0 0 to=9,0 count=3")
        let kinds = parsed.map { step -> String in
            switch step.command {
            case .down: return "down"
            case .move: return "move"
            default: return "?"
            }
        }
        #expect(kinds == ["down", "move", "move"])
    }

    @Test func stepsAreInTimeOrderAndLinesKeepTheirOrderAtOneTime() throws {
        let parsed = try steps("""
            20 mark late
            10 mark a
            10 mark b
            """)
        #expect(parsed.map(\.command) == [.mark("a"), .mark("b"), .mark("late")])
    }

    @Test func tapsAndSqueezesCarryTheSettingsWord() throws {
        let parsed = try steps("""
            0 tap app
            1 tap ignore
            2 tap system
            3 squeeze began
            4 squeeze ended ignore
            """)
        #expect(parsed.map(\.command) == [
            .tap(.application), .tap(.ignore), .tap(.systemShortcut),
            .squeeze(.began, .application), .squeeze(.ended, .ignore),
        ])
    }

    @Test func upMayLeaveItsPlaceOut() throws {
        #expect(try steps("0 pen up")[0].command == .up(nil))
        guard case .up(let pose?) = try steps("0 pen up 9 8")[0].command else {
            Issue.record("not an up with a pose")
            return
        }
        #expect(pose.x == 9 && pose.y == 8)
    }

    @Test(arguments: [
        ("0 nothing", 1),
        ("x pen hover 0 0", 1),
        ("-1 mark a", 1),
        ("0 mark a\n1 pen", 2),
        ("0 pen sideways 0 0", 1),
        ("0 pen hover 0", 1),
        ("0 pen hover 0 nan", 1),
        ("0 pen hover 0 0 force=0.5", 1),
        ("0 pen down 0 0 dist=0.5", 1),
        ("0 pen down 0 0 force=2", 1),
        ("0 pen down 0 0 alt=91", 1),
        ("0 pen down 0 0 wobble=1", 1),
        ("0 pen down 0 0 count=3", 1),
        ("0 pen down 0 0 to=1,1", 1),
        ("0 pen down 0 0 hz=10", 1),
        ("0 pen down 0 0 to=1,1 count=2 hz=0", 1),
        ("0 pen cancel 1 1", 1),
        ("0 pen up 1 1 count=2 to=3,3", 1),
        ("0 tap", 1),
        ("0 tap often", 1),
        ("0 squeeze", 1),
        ("0 squeeze hard", 1),
        ("3600001 mark late", 1),
        ("3599999 pen move 0 0 to=1,1 count=3 hz=1", 1),
    ])
    func aBadLineIsRefusedWithItsNumber(text: String, line: Int) {
        #expect(failure(text)?.line == line)
    }

    @Test func tooManySamplesAreRefused() {
        #expect(failure("0 pen move 0 0 to=1,1 count=2000001")?.line == 1)
    }
}

@MainActor
struct GuestStylusScriptRunTests {
    private func drive(_ text: String) throws -> [GuestStylusSample] {
        let box = SampleBox()
        let state = GuestStylusState { box.samples.append($0) }
        let run = GuestStylusScriptRun(state: state, owner: state.attach())
        for step in try steps(text) { run.perform(step.command) }
        return box.samples
    }

    private final class SampleBox {
        var samples: [GuestStylusSample] = []
    }

    @Test func aStrokeIsHoverContactAndOut() throws {
        let samples = try drive("""
            0 pen hover 10 10
            1 pen down 10 10
            2 pen move 20 20
            3 pen up 20 20
            4 pen hoverend
            """)
        // The lift at the place of the last sample has no final point of its own.
        #expect(samples.map { "\($0.inRange) \($0.contact)" } == [
            "true false", "true true", "true true", "true false", "false false",
        ])
        #expect(samples[2].x == 20 && samples[2].force == 0.5)
    }

    @Test func eachDownIsATouchOfItsOwn() throws {
        let samples = try drive("""
            0 pen down 0 0
            1 pen up
            2 pen down 5 5
            3 pen up
            """)
        #expect(samples.filter(\.contact).count == 2)
        #expect(samples.last?.inRange == false)
    }

    @Test func aMarkIsReturnedAndSendsNothing() {
        let box = SampleBox()
        let state = GuestStylusState { box.samples.append($0) }
        let run = GuestStylusScriptRun(state: state, owner: state.attach())
        #expect(run.perform(.mark("here")) == "here")
        #expect(box.samples.isEmpty)
    }

    @Test func aRunOfAReplacedOwnerSendsNothing() {
        let box = SampleBox()
        let state = GuestStylusState { box.samples.append($0) }
        let run = GuestStylusScriptRun(state: state, owner: state.attach())
        _ = state.attach()
        run.perform(.hover(GuestStylusPose(x: 1, y: 1)))
        run.perform(.down(GuestStylusPose(x: 1, y: 1, force: 1, maximumForce: 1)))
        #expect(box.samples.isEmpty)
    }

    @Test func aTapAtTheSettingsWordSwitchesTheEraser() throws {
        let samples = try drive("""
            0 pen hover 1 1
            1 tap app
            2 tap ignore
            """)
        // Hover, then out and in with the other end; the ignored tap is nothing.
        #expect(samples.map { "\($0.inRange) \($0.eraser)" } == ["true false", "false false", "true true"])
    }
}
#endif
