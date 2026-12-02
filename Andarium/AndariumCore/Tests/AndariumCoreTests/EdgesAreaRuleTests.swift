// SPDX-License-Identifier: GPL-2.0-or-later

import Testing
@testable import AndariumCore

// `EdgesAreaRule`: the table of what the guest takes and what the session says, row by row and over every input.

struct EdgesAreaRuleTests {
    private typealias Area = EdgesAreaRule.Area
    private static let outcomes: [EdgesLink.Outcome] = [.none, .boot, .told, .failed]

    private func area(
        _ option: ScreenArea, helper: Bool = true, bottomIsSafe: Bool = false, _ outcome: EdgesLink.Outcome,
        covered: Bool = true
    ) -> Area {
        EdgesAreaRule.area(option: option, helper: helper, bottomIsSafe: bottomIsSafe, outcome: outcome, covered: covered)
    }

    // MARK: The cover's keys

    @Test func theCoversKeysAreOnTheEdgeFromTheStartUnderWholeScreenUntilAnExchangeFails() {
        for outcome in Self.outcomes {
            #expect(
                EdgesAreaRule.coverKeysOnTheEdge(option: .whole, helper: true, outcome: outcome) == (outcome != .failed),
                "\(outcome)")
            for (option, helper) in [(ScreenArea.safeArea, true), (.bottom, true), (.whole, false), (.bottom, false)] {
                #expect(!EdgesAreaRule.coverKeysOnTheEdge(option: option, helper: helper, outcome: outcome), "\(option) \(helper) \(outcome)")
            }
        }
    }

    // MARK: The area

    @Test func safeAreaIsTheSafeAreaWhateverHappens() {
        for outcome in Self.outcomes {
            for covered in [true, false] {
                #expect(area(.safeArea, outcome, covered: covered) == .safe, "\(outcome) \(covered)")
            }
        }
    }

    @Test func extendToBottomWithTheHelperWaitsForTheFirstOutcomeAndThenStandsWhateverItWas() {
        #expect(area(.bottom, .none) == .safe, "strict boot")
        for covered in [true, false] {
            #expect(area(.bottom, .told, covered: covered) == .bottom)
            // After a failure the area stands, told nothing.
            #expect(area(.bottom, .failed, covered: covered) == .bottom)
        }
    }

    @Test func extendToBottomWithTheHelperTakesItsAreaFromTheFirstFrameOfABootThatWasTold() {
        for covered in [true, false] { #expect(area(.bottom, .boot, covered: covered) == .bottom) }
        // The bottom area of a window is its safe area, told or not.
        #expect(area(.bottom, bottomIsSafe: true, .boot) == .safe)
    }

    @Test func extendToBottomWithoutTheHelperHasItsAreaFromTheStart() {
        for outcome in Self.outcomes {
            #expect(area(.bottom, helper: false, outcome) == .bottom)
            #expect(area(.safeArea, helper: false, outcome) == .safe)
        }
    }

    @Test func wholeScreenIsTheWholeScreenOnlyWhenToldAndCovered() {
        #expect(area(.whole, .none) == .safe, "strict boot")
        #expect(area(.whole, .none, covered: false) == .safe)
        #expect(area(.whole, .told, covered: true) == .whole)
        #expect(area(.whole, .told, covered: false) == .bottom, "the camera stays clear")
        #expect(area(.whole, .failed, covered: true) == .safe, "kept to the safe area")
        #expect(area(.whole, .failed, covered: false) == .safe)
    }

    @Test func wholeScreenIsTheWholeScreenFromTheFirstFrameOfABootThatWasToldAndStillCovered() {
        #expect(area(.whole, .boot, covered: true) == .whole)
        #expect(area(.whole, .boot, covered: false) == .bottom, "a need the told shape does not cover keeps the camera clear")
        #expect(area(.whole, helper: false, .boot) == .bottom, "without the helper Whole screen is Extend to bottom, told or not")
        #expect(area(.safeArea, .boot) == .safe)
    }

    @Test func theBottomAreaOfAWindowIsItsSafeArea() {
        for outcome in Self.outcomes {
            for helper in [true, false] {
                #expect(area(.bottom, helper: helper, bottomIsSafe: true, outcome) == .safe, "\(outcome) \(helper)")
            }
        }
    }

    @Test func noOptionTakesMoreThanItGivesOnAnyInput() {
        for option in ScreenArea.allCases {
            for helper in [true, false] {
                for bottomIsSafe in [true, false] {
                    for outcome in Self.outcomes {
                        for covered in [true, false] {
                            let result = area(option, helper: helper, bottomIsSafe: bottomIsSafe, outcome, covered: covered)
                            let name = "\(option) \(helper) \(bottomIsSafe) \(outcome) \(covered)"
                            switch option {
                            case .safeArea: #expect(result == .safe, "\(name)")
                            case .bottom: #expect(result <= .bottom, "\(name)")
                            case .whole: break
                            }
                            // Whole screen is given only to an answered, covered, helped option 3.
                            if result == .whole {
                                #expect(option == .whole && helper && (outcome == .told || outcome == .boot) && covered, "\(name)")
                            }
                            // A boot with the helper takes nothing before its first outcome.
                            if helper && outcome == .none { #expect(result == .safe, "\(name)") }
                        }
                    }
                }
            }
        }
    }

    // MARK: The notice

    private func notice(
        _ option: ScreenArea, helper: Bool = true, _ outcome: EdgesLink.Outcome, bottomIsSafe: Bool = false,
        covered: Bool = false, dismissed: Bool = false
    ) -> EdgesNotice.Kind? {
        let area = EdgesAreaRule.area(option: option, helper: helper, bottomIsSafe: bottomIsSafe, outcome: outcome, covered: covered)
        return EdgesAreaRule.notice(option: option, helper: helper, outcome: outcome, area: area, dismissed: dismissed)
    }

    @Test func wholeScreenAfterAFailureSaysAndroidKeptToTheSafeArea() {
        #expect(notice(.whole, .failed) == .keptToSafeArea)
        #expect(notice(.whole, .failed, covered: true) == .keptToSafeArea)
    }

    @Test func extendToBottomAfterAFailureSaysAndroidMayBePartlyCoveredWhereTheAreaReachesBelowTheSafeArea() {
        #expect(notice(.bottom, .failed) == .partlyCovered)
        // Never in a window or in Recovery, where the bottom area is the safe area.
        #expect(notice(.bottom, .failed, bottomIsSafe: true) == nil)
    }

    @Test func thereIsNoNoticeUnderSafeAreaWithoutTheHelperAfterAnAnswerBeforeAnOutcomeOrOnceDismissed() {
        for outcome in Self.outcomes {
            #expect(notice(.safeArea, outcome) == nil, "safe area \(outcome)")
            for option in ScreenArea.allCases { #expect(notice(option, helper: false, outcome) == nil, "no helper \(option) \(outcome)") }
        }
        for option in ScreenArea.allCases {
            #expect(notice(option, .told) == nil, "after an answer, \(option)")
            #expect(notice(option, .none) == nil, "before an outcome, \(option)")
            #expect(notice(option, .boot) == nil, "a boot that was told has failed nothing, \(option)")
            #expect(notice(option, .failed, dismissed: true) == nil, "dismissed, \(option)")
        }
    }

    @Test func aNoticeIsOnlyEverOverTheAreaItsWordsDescribe() {
        for option in ScreenArea.allCases {
            for helper in [true, false] {
                for bottomIsSafe in [true, false] {
                    for outcome in Self.outcomes {
                        for covered in [true, false] {
                            let result = area(option, helper: helper, bottomIsSafe: bottomIsSafe, outcome, covered: covered)
                            let kind = EdgesAreaRule.notice(
                                option: option, helper: helper, outcome: outcome, area: result, dismissed: false)
                            let name = "\(option) \(helper) \(bottomIsSafe) \(outcome) \(covered)"
                            switch kind {
                            case .keptToSafeArea?: #expect(option == .whole && result == .safe && outcome == .failed, "\(name)")
                            case .partlyCovered?: #expect(option == .bottom && result == .bottom && outcome == .failed, "\(name)")
                            case nil: break
                            }
                            // Every failure with the helper that took more than nothing says so.
                            if helper, outcome == .failed, option == .whole || result == .bottom {
                                #expect(kind != nil, "\(name)")
                            }
                        }
                    }
                }
            }
        }
    }
}
