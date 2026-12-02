// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Testing
import UIKit
@testable import Andarium

/// What Andarium tells a real Android of the screen's edges, with the display edges helper in the image
/// (`EdgesRuntime`, `EdgesLink`), and what it does with a release that has none. Runs alone with
/// ANDARIUM_EDGES_TESTS=1 and ANDARIUM_GUEST_INSTANCE=edges, on an isolated guest. A release whose manifest
/// names `android.display_edges` is told the screen (the accepted release's does, and a proof release,
/// `stage-system-image.py --unsigned-proof`, can); a release without it is asked nothing. The Simulator or
/// the Mac the test runs on decides the device class: the folding iPhone Simulator in the cover and the inner pose
/// (`TEST_RUNNER_ANDARIUM_FOLD_POSE`), an island iPhone, a notch iPhone and an iPad each run it once. The
/// option under test is "Whole screen" unless ANDARIUM_EDGES_AREA=bottom asks for "Extend to bottom".
///
/// Told, from the guest's start:
/// - The guest has the safe area at every sample until its first exchange has ended. On a folding display the
///   safe area is the plan's rectangle, not nil. A boot that was told the shape (the release names `edges` among
///   its boot options, `AppModel.releaseTakesEdgesAtBoot`) has its area from the first frame instead, and the first
///   exchange is its check.
/// - The helper's answer is the host's request's: its generation and digest, and the framework has the
///   cutout the host sent (`dumpsys display` reports bounds that contain the requested ones and reach at most
///   2 px beyond them, and the helper's overlay slot is enabled; `EdgesMeasuredBounds`, whose rule and parser
///   `EdgesMeasuredBoundsTests` check without a guest).
/// - Under "Whole screen" the answer lets the guest grow.
/// - A shell that turns the slots off during the run is found and repaired by the next return to the
///   foreground, in one exchange, and the guest keeps its area throughout.
/// - A helper that is disabled (`pm disable-user`) answers nothing: the next return's exchange fails, and the
///   guest keeps the safe area under "Whole screen" with the notice, or its area told nothing under "Extend to
///   bottom" with the notice that Android may be partly covered.
///
/// Untold, with a release that has no helper: nothing is asked at any time, the guest has the safe area under
/// "Whole screen" and its area from the start under "Extend to bottom", and no notice shows.
///
/// The rest of the cases run without an image, in `EdgesRuntimeTests`; what only a real image shows is the
/// cutout above and the helper's own answers.
@MainActor
struct EdgesGuestTests {
    private static let slots = ["android.kernarium.edges:edges_a", "android.kernarium.edges:edges_b"]

    /// The option the run puts under test.
    private static var area: ScreenArea {
        ProcessInfo.processInfo.environment["ANDARIUM_EDGES_AREA"] == "bottom" ? .bottom : .whole
    }

    private func overlayEnabled(_ operations: AdbGuestOperations) async throws -> Bool {
        let result = try await operations.shell("cmd overlay list --user 0 android", limit: .seconds(30))
        return result.text.split(separator: "\n").contains { $0.contains("[x]") && $0.contains("android.kernarium.edges") }
    }

    /// The rectangle the guest has: the plan's on a folding display, the layout's elsewhere, and nil where the
    /// scene's own safe area places it.
    private func rectangle(of model: AppModel) -> CGRect? { model.sessionPlan?.guest ?? model.guestArea }

    /// The rectangle of a guest that has the safe area: nil on a display the scene's layout places, the plan's
    /// rectangle on a folding one.
    private func safeRectangle(of model: AppModel) -> CGRect? {
        model.fold.flatMap { SessionPlan($0, area: .safeArea, housingCovered: false)?.guest }
    }

    /// What the model showed from the guest's start, one sample every 50 ms (the guest boots and wakes for
    /// minutes before the test's own steps begin, so the helper may answer before them).
    private final class Samples: @unchecked Sendable {
        var count = 0
        var wrong: [String] = []
        /// How many samples were of a boot that was told the shape, and the digest of what it told.
        var told = 0
        var toldDigest: String?
        /// The first sample found a release that takes the shape at boot, a scene that needs one on a display the
        /// guest does not share with a fold, so that its boot had to be told.
        var eligible: Bool?
    }

    @Test(.timeLimit(.minutes(25)))
    func theGuestGrowsOnlyOnTheAnswerToItsOwnRequestAndNothingIsAskedWithoutTheHelper() async throws {
        guard ProcessInfo.processInfo.environment["ANDARIUM_EDGES_TESTS"] == "1" else { return }
        try #require(ProcessInfo.processInfo.environment["ANDARIUM_GUEST_INSTANCE"] == "edges")
        let samples = Samples()
        // Until its first exchange has ended a guest with a helper has the safe area, unless the boot was told the
        // shape; one without has what the option gives it at once, and nothing is ever asked of it.
        let sample: @MainActor (AppModel) -> Void = { [self] model in
            samples.count += 1
            if model.displayEdges >= 1 {
                if samples.eligible == nil {
                    samples.eligible = model.releaseTakesEdgesAtBoot && model.fold == nil && model.screen?.fillsScreen == true
                        && model.areaInForce != .safeArea && model.edgesNeed?.layout != nil
                        && model.edgesNeed?.payload.body != nil
                }
                if model.edgesLink.outcome == .boot {
                    // A boot that was told the shape has its area from the first frame: the layout's rectangle under
                    // Whole screen, and Extend to bottom's under that option.
                    samples.told += 1
                    if samples.toldDigest == nil { samples.toldDigest = model.edgesLink.held?.digest }
                    if model.fold == nil, let screen = model.screen, screen.fillsScreen {
                        let expected: CGRect? = switch model.areaInForce {
                        case .whole: model.edgesNeed?.layout?.guest
                        case .bottom: GuestEdges.bottomArea(for: screen, bottomDeferred: model.sessionDefersBottomEdge)
                        case .safeArea: nil
                        }
                        if let expected, model.guestAreaKind != .safe, rectangle(of: model) != expected {
                            samples.wrong.append(
                                "a boot that was told the shape has \(String(describing: rectangle(of: model))), not \(expected)")
                        }
                    } else if model.areaInForce == .whole, model.edgesNeed?.layout != nil,
                              rectangle(of: model) == safeRectangle(of: model) {
                        samples.wrong.append("a boot that was told the shape has the safe area, not its own")
                    }
                    return
                }
                guard model.edgesLink.outcome == .none else { return }
                if rectangle(of: model) != safeRectangle(of: model) {
                    samples.wrong.append("the guest is at \(String(describing: rectangle(of: model))) before Android was told")
                }
            } else if model.edgesLink.outcome != .none || model.edgesLink.sending != nil || model.edgesNoticeShowing {
                samples.wrong.append("a release without the helper has an exchange or a notice")
            }
        }
        // The helper is enabled again whatever happens.
        try await withAndroidGuest(
            cleanupCommand: "pm enable --user 0 android.kernarium.edges", prepare: { $0.screenArea = Self.area },
            sampling: sample
        ) { model, operations in
            let runtime = try #require(model.driver as? LiveRuntime)
            guard model.displayEdges >= 1 else {
                // Untold: let the guest boot and the scene settle, then look once more.
                try await Task.sleep(for: .seconds(20))
                #expect(samples.count >= 1 && samples.wrong == [], "\(samples.wrong)")
                #expect(model.edgesLink.outcome == .none && !model.edgesNoticeShowing)
                runtime.edges.foreground()
                try await Task.sleep(for: .seconds(2))
                #expect(model.edgesLink.sending == nil && model.edgesLink.outcome == .none)
                if model.areaInForce == .whole {
                    #expect(rectangle(of: model) == safeRectangle(of: model), "Whole screen without the helper")
                }
                return
            }
            // Boot completed: the host asks, and the first answer or failure ends the wait. The sampler goes on
            // through it, so that an early grow while the helper is still pending is seen.
            let deadline = ContinuousClock.now + .seconds(120)
            while model.edgesLink.outcome == .none || model.edgesLink.outcome == .boot, ContinuousClock.now < deadline {
                try await Task.sleep(for: .milliseconds(50))
            }
            // The samples before the answer are the whole of the proof that the guest waits: at least one, or
            // the test proved nothing.
            #expect(samples.count >= 1, "the helper answered before a single sample was taken")
            #expect(samples.wrong == [], "before the answer")
            #expect(model.edgesLink.outcome == .told, "\(String(describing: model.edgesLink.outcome))")
            let held = try #require(model.edgesLink.held, "the helper gave no answer")
            let property = try await operations.shell("getprop sys.kernarium.edges.state", limit: .seconds(15))
            let answer = try #require(EdgesAnswer(parsingOutput: Data(property.text.utf8)))
            #expect(answer.state == .applied || answer.state == .off)
            let digest: EdgesAnswer.Digest = held == .off ? .off : .value(held.digest)
            #expect(answer.digest == digest, "the answer's digest is not the request's")
            // A release that takes the shape at boot, on a scene that needs one, was told it: a boot that was not
            // is the start that lost its shape before the guest ran.
            #expect(samples.eligible != true || samples.told >= 1, "an eligible boot was never told the shape")
            // A boot that was told the shape reports that it applied it: the digest of what it was told.
            if let toldDigest = samples.toldDigest {
                let boot = try await operations.shell("getprop sys.kernarium.edges.boot", limit: .seconds(15))
                #expect(
                    boot.text.trimmingCharacters(in: .whitespacesAndNewlines) == "applied:\(toldDigest)",
                    "the framework's report of the boot is not the told shape's: \(boot.text)")
            }
            if model.areaInForce == .whole, model.edgesNeed?.layout != nil {
                #expect(rectangle(of: model) != safeRectangle(of: model), "the guest stays in the safe area after the answer")
            }
            if let body = held.body {
                #expect(try await overlayEnabled(operations), "the helper's slot is not enabled")
                let display = try await operations.shell("dumpsys display", limit: .seconds(30))
                let measured = try #require(
                    EdgesMeasuredBounds.parse(dumpsys: display.text), "`dumpsys display` has no cutout in the format this reads")
                #expect(measured.problems(against: body) == [], "the framework's cutout is not the request's")
            }

            // Something else turns the slots off: the next return finds them off and puts the shape back in the
            // one exchange, with the guest in its area throughout.
            let grown = rectangle(of: model)
            for slot in Self.slots {
                _ = try await operations.shell("cmd overlay disable --user 0 \(slot)", limit: .seconds(30))
            }
            #expect(try await !overlayEnabled(operations), "the slots stay on")
            runtime.edges.foreground()
            let repairDeadline = ContinuousClock.now + .seconds(60)
            var repaired = false
            while !repaired, ContinuousClock.now < repairDeadline {
                #expect(rectangle(of: model) == grown, "the guest left its area during the repair")
                try await Task.sleep(for: .milliseconds(50))
                repaired = try await overlayEnabled(operations)
            }
            #expect(repaired && model.edgesLink.outcome == .told && !model.edgesNoticeShowing)

            // The helper is disabled: the next return's exchange finds nothing that answers (its bound is 30 s).
            let disabled = try await operations.shell("pm disable-user --user 0 android.kernarium.edges", limit: .seconds(30))
            #expect(disabled.exitCode == 0, "\(disabled.text)")
            runtime.edges.foreground()
            let disabledDeadline = ContinuousClock.now + .seconds(90)
            while model.edgesLink.outcome != .failed, ContinuousClock.now < disabledDeadline {
                try await Task.sleep(for: .milliseconds(100))
            }
            #expect(model.edgesLink.outcome == .failed, "a disabled helper was found to answer")
            if model.areaInForce == .bottom {
                #expect(rectangle(of: model) != safeRectangle(of: model), "with the helper disabled: the area stays")
                #expect(model.edgesNoticeKind == .partlyCovered)
            } else {
                #expect(rectangle(of: model) == safeRectangle(of: model), "with the helper disabled")
                #expect(model.edgesNoticeKind == .keptToSafeArea)
            }
        }
    }
}
