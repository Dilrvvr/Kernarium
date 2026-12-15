// SPDX-License-Identifier: GPL-2.0-or-later

#if DEBUG
import Foundation

/// A timed script of what UIKit says of an Apple Pencil, for the tests of the
/// host's handling of it below UIKit: no Pencil is needed, and the real state
/// machine and its owner rules run. Debug builds only; an application's
/// Release build, which is the App Store's, has neither the script nor the
/// source that plays it.
///
/// A script is text, one command a line, `#` to the end of the line a comment.
/// Every line begins with the time in milliseconds from the start of the run (a
/// decimal), and positions are in the touchscreen's range, 0 through 32767 on
/// both axes; a position outside it is over the letterbox, off the display.
///
///     T pen hover X Y [alt=DEG] [az=DEG] [dist=D] [to=X,Y] [count=N] [hz=HZ]
///     T pen hoverend
///     T pen down|move X Y [force=F|none] [alt=DEG] [az=DEG] [to=X,Y] [count=N] [hz=HZ]
///     T pen up [X Y] [force=F|none] [alt=DEG] [az=DEG]
///     T pen cancel
///     T tap ignore|app|system
///     T squeeze began|changed|ended|cancelled [ignore|app|system]
///     T mark TEXT
///
/// `hover` is a hover recogniser's began or changed, `down`, `move`, `up` and
/// `cancel` are a touch's four callbacks, `tap` and `squeeze` the Pencil
/// interaction's (the word is what the iPad's Pencil setting says: `app`, the
/// default of a squeeze, is an action the application carries out). `force` is
/// the fraction of the Pencil's largest force, 0 through 1, default 0.5, and
/// `none` a Pencil that reports none. `alt` is the altitude in degrees, 0 flat
/// through 90 upright (the default), `az` the direction from the tip toward the
/// cap in degrees, 0 toward +x and 90 toward +y (down the view), `dist` a
/// hover's height, 0 through 1. With `count` the samples run from X,Y to `to`
/// in equal steps; `hz` spaces them 1/HZ seconds apart, and without it they
/// all fall at time T. An `up` with a position sends that point first only
/// when it falls `GuestStylusState.liftSampleSpacing` or more after the
/// previous report.
public struct GuestStylusScript: Equatable, Sendable {
    public enum Command: Equatable, Sendable {
        case hover(GuestStylusPose)
        case hoverEnd
        case down(GuestStylusPose)
        case move(GuestStylusPose)
        /// The pose where the touch ended; nil is where it was last known.
        case up(GuestStylusPose?)
        case cancel
        case tap(GuestPencilAction)
        case squeeze(GuestPencilPhase, GuestPencilAction)
        case mark(String)
    }

    public struct Step: Equatable, Sendable {
        public var milliseconds: Double
        public var command: Command
    }

    public struct Failure: Error, Equatable, Sendable {
        public var line: Int
        public var reason: String
    }

    /// What a script asks for at most.
    public static let maximumSteps = 2_000_000
    public static let maximumMilliseconds = 3_600_000.0
    /// The largest force of the scripted Pencil, which `force` is a fraction of.
    public static let maximumForce = 4.0
    public static let maximumPosition = 32767.0

    /// In time order; steps at one time keep the order of their lines.
    public private(set) var steps: [Step]

    public static func parse(_ text: String) -> Result<GuestStylusScript, Failure> {
        var steps: [Step] = []
        var number = 0
        for raw in text.split(separator: "\n", omittingEmptySubsequences: false) {
            number += 1
            let line = raw.split(separator: "#", maxSplits: 1, omittingEmptySubsequences: false).first ?? ""
            let words = line.split(whereSeparator: { $0 == " " || $0 == "\t" || $0 == "\r" }).map(String.init)
            if words.isEmpty { continue }
            do {
                steps += try Parser(line: number, words: words).steps()
            } catch let failure as Failure {
                return .failure(failure)
            } catch {
                return .failure(Failure(line: number, reason: "\(error)"))
            }
            if steps.count > maximumSteps {
                return .failure(Failure(line: number, reason: "more than \(maximumSteps) steps"))
            }
        }
        let ordered = steps.enumerated().sorted {
            $0.element.milliseconds != $1.element.milliseconds
                ? $0.element.milliseconds < $1.element.milliseconds : $0.offset < $1.offset
        }
        return .success(GuestStylusScript(steps: ordered.map(\.element)))
    }

    private struct Parser {
        let line: Int
        let words: [String]

        func fail(_ reason: String) -> Failure {
            Failure(line: line, reason: reason)
        }

        func number(_ word: String, _ what: String) throws -> Double {
            guard let value = Double(word), value.isFinite else { throw fail("\(what) is not a number: \(word)") }
            return value
        }

        func steps() throws -> [Step] {
            let at = try number(words[0], "the time")
            guard at >= 0, at <= GuestStylusScript.maximumMilliseconds else { throw fail("the time is out of range") }
            guard words.count >= 2 else { throw fail("no command") }
            switch words[1] {
            case "pen":
                return try pen(at: at)
            case "tap":
                guard words.count == 3 else { throw fail("tap takes ignore, app or system") }
                return [Step(milliseconds: at, command: .tap(try action(words[2])))]
            case "squeeze":
                guard words.count == 3 || words.count == 4 else {
                    throw fail("squeeze takes a phase and optionally an action")
                }
                let phase: GuestPencilPhase
                switch words[2] {
                case "began": phase = .began
                case "changed": phase = .changed
                case "ended": phase = .ended
                case "cancelled": phase = .cancelled
                default: throw fail("squeeze phase is began, changed, ended or cancelled: \(words[2])")
                }
                let chosen = words.count == 4 ? try action(words[3]) : .application
                return [Step(milliseconds: at, command: .squeeze(phase, chosen))]
            case "mark":
                return [Step(milliseconds: at, command: .mark(words.dropFirst(2).joined(separator: " ")))]
            default:
                throw fail("unknown command: \(words[1])")
            }
        }

        func action(_ word: String) throws -> GuestPencilAction {
            switch word {
            case "ignore": return .ignore
            case "app": return .application
            case "system": return .systemShortcut
            default: throw fail("the action is ignore, app or system: \(word)")
            }
        }

        struct Options {
            var force: Double? = 0.5
            var altitude = 90.0
            var azimuth = 0.0
            var distance = 0.0
            var to: (x: Double, y: Double)?
            var count = 1
            var hz: Double?
            var given = Set<String>()
        }

        func options(_ words: ArraySlice<String>) throws -> Options {
            var result = Options()
            for word in words {
                let parts = word.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
                guard parts.count == 2 else { throw fail("an option is name=value: \(word)") }
                let key = String(parts[0])
                let value = String(parts[1])
                result.given.insert(key)
                switch key {
                case "force":
                    if value == "none" {
                        result.force = nil
                    } else {
                        let force = try number(value, "force")
                        guard force >= 0, force <= 1 else { throw fail("force is 0 through 1") }
                        result.force = force
                    }
                case "alt":
                    result.altitude = try number(value, "alt")
                    guard result.altitude >= 0, result.altitude <= 90 else { throw fail("alt is 0 through 90") }
                case "az":
                    result.azimuth = try number(value, "az")
                case "dist":
                    result.distance = try number(value, "dist")
                    guard result.distance >= 0, result.distance <= 1 else { throw fail("dist is 0 through 1") }
                case "to":
                    let pair = value.split(separator: ",", omittingEmptySubsequences: false)
                    guard pair.count == 2 else { throw fail("to is X,Y") }
                    result.to = (try number(String(pair[0]), "to"), try number(String(pair[1]), "to"))
                case "count":
                    guard let count = Int(value), count >= 1, count <= GuestStylusScript.maximumSteps else {
                        throw fail("count is a whole number from 1 to \(GuestStylusScript.maximumSteps)")
                    }
                    result.count = count
                case "hz":
                    result.hz = try number(value, "hz")
                    guard let hz = result.hz, hz > 0 else { throw fail("hz is above 0") }
                default:
                    throw fail("unknown option: \(key)")
                }
            }
            return result
        }

        func pen(at start: Double) throws -> [Step] {
            guard words.count >= 3 else { throw fail("pen takes a state") }
            let state = words[2]
            switch state {
            case "hoverend", "cancel":
                guard words.count == 3 else { throw fail("\(state) takes nothing more") }
                return [Step(milliseconds: start, command: state == "cancel" ? .cancel : .hoverEnd)]
            case "up" where words.count == 3:
                return [Step(milliseconds: start, command: .up(nil))]
            case "hover", "down", "move", "up":
                break
            default:
                throw fail("pen state is hover, hoverend, down, move, up or cancel: \(state)")
            }
            guard words.count >= 5 else { throw fail("\(state) takes X Y") }
            let x = try number(words[3], "X")
            let y = try number(words[4], "Y")
            let options = try options(words.dropFirst(5))
            let hovering = state == "hover"
            if hovering, options.given.contains("force") { throw fail("force is for a touch") }
            if !hovering, options.given.contains("dist") { throw fail("dist is for a hover") }
            let sampled = state == "hover" || state == "move" || state == "down"
            if !sampled, options.given.contains("to") || options.given.contains("count")
                || options.given.contains("hz") {
                throw fail("\(state) is one sample")
            }
            if options.count > 1, options.to == nil { throw fail("count needs to") }
            if options.to != nil, options.count == 1 { throw fail("to needs a count above 1") }
            if options.hz != nil, options.count == 1 { throw fail("hz needs a count above 1") }

            var steps: [Step] = []
            for index in 0..<options.count {
                let fraction = options.count > 1 ? Double(index) / Double(options.count - 1) : 0
                let to = options.to ?? (x, y)
                let at = start + (options.hz.map { Double(index) * 1000 / $0 } ?? 0)
                guard at <= GuestStylusScript.maximumMilliseconds else { throw fail("the run is longer than an hour") }
                let pose = Self.pose(
                    x: x + (to.x - x) * fraction, y: y + (to.y - y) * fraction, hovering: hovering, options)
                let command: Command
                switch state {
                case "hover": command = .hover(pose)
                case "down": command = .down(pose)
                case "move": command = .move(pose)
                default: command = .up(pose)
                }
                // Only the first sample of a stroke is its beginning.
                steps.append(Step(milliseconds: at, command: state == "down" && index > 0 ? .move(pose) : command))
            }
            return steps
        }

        static func pose(x: Double, y: Double, hovering: Bool, _ options: Options) -> GuestStylusPose {
            let limit = GuestStylusScript.maximumPosition
            let inside = x >= 0 && x <= limit && y >= 0 && y <= limit
            let radians = options.azimuth * .pi / 180
            let force = options.force.map { $0 * GuestStylusScript.maximumForce }
            return GuestStylusPose(
                x: min(max(x, 0), limit), y: min(max(y, 0), limit), inside: inside,
                force: hovering ? 0 : force ?? 0, maximumForce: hovering || force == nil ? 0 : GuestStylusScript.maximumForce,
                altitude: options.altitude * .pi / 180, azimuthX: cos(radians), azimuthY: sin(radians),
                distance: hovering ? options.distance : 0)
        }
    }
}

/// One run of a script: the commands a state is driven with, as one view's
/// owner drives it. Each `down` begins a Pencil touch of its own, as UIKit
/// gives each one a new object.
@MainActor
public final class GuestStylusScriptRun {
    private let state: GuestStylusState
    private let owner: GuestStylusState.Owner
    private var stroke = 0

    public init(state: GuestStylusState, owner: GuestStylusState.Owner) {
        self.state = state
        self.owner = owner
    }

    /// Carries out `command`; a mark's text is returned for the caller to log.
    @discardableResult
    public func perform(_ command: GuestStylusScript.Command) -> String? {
        switch command {
        case .hover(let pose):
            state.hoverChanged(owner, pose: pose)
        case .hoverEnd:
            state.hoverEnded(owner)
        case .down(let pose):
            stroke += 1
            state.touchBegan(owner, touch: stroke, pose: pose)
        case .move(let pose):
            state.touchMoved(owner, touch: stroke, poses: [pose])
        case .up(let pose):
            state.touchEnded(owner, touch: stroke, pose: pose)
        case .cancel:
            state.touchCancelled(owner, touch: stroke)
        case .tap(let action):
            state.doubleTap(owner, action: action)
        case .squeeze(let phase, let action):
            state.squeeze(owner, phase: phase, action: action)
        case .mark(let text):
            return text
        }
        return nil
    }
}
#endif
