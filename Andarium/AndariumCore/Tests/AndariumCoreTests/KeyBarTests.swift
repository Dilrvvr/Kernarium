// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// The key bar's layout rule (`KeyBar.swift`) and what the whole-screen edges make of its
// room (`GuestEdges.outcome(keyBar:)`). The readings are the iPhone 15 Pro Max the side keys'
// device rounds ran on (430 x 932, the home indicator's band 34 points) and an iPad Air
// 11-inch (820 x 1180, a band of 20 points).

private func rect(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat) -> CGRect {
    CGRect(x: x, y: y, width: w, height: h)
}

private func phone(
    size: CGSize, top: CGFloat = 59, bottom: CGFloat = 34, radius: CGFloat = 55, band: CGFloat? = 54,
    model: String = "iPhone16,2"
) -> ScreenReading {
    let window = CGRect(origin: .zero, size: size)
    return ScreenReading(
        device: .phone, window: window, safeArea: rect(0, top, size.width, size.height - top - bottom),
        occlusions: band.map { [rect(0, 0, size.width, $0)] } ?? [], corners: .uniform(radius), cornersWindow: size,
        model: model, nativeScale: 3, fillsScreen: true)
}

private func pad(size: CGSize, bottom: CGFloat = 20) -> ScreenReading {
    ScreenReading(
        device: .pad, window: CGRect(origin: .zero, size: size),
        safeArea: rect(0, 0, size.width, size.height - bottom), occlusions: [rect(0, 0, size.width, 32)],
        corners: .uniform(32), cornersWindow: size, model: "iPad14,9", nativeScale: 2, fillsScreen: true)
}

private let iPhone15ProMax = phone(size: CGSize(width: 430, height: 932))
private let iPhone15ProMaxTurned = ScreenReading(
    device: .phone, window: rect(0, 0, 932, 430), safeArea: rect(59, 0, 814, 396), occlusions: [],
    corners: .uniform(55), cornersWindow: CGSize(width: 932, height: 430), model: "iPhone16,2", nativeScale: 3,
    fillsScreen: true)
private let iPadAir = pad(size: CGSize(width: 820, height: 1180))

private func layout(
    _ reading: ScreenReading, keyBar: Bool, area: ScreenArea = .whole, deferred: Bool = true
) throws -> WholeScreenLayout {
    let outcome = GuestEdges.outcome(for: reading, bottomDeferred: deferred, area: area, keyBar: keyBar)
    guard case .layout(let layout) = outcome else { throw NoLayout(outcome: outcome) }
    return layout
}

private struct NoLayout: Error { var outcome: GuestEdges.Outcome }

struct KeyBarMetricsTests {
    @Test func theKeysAre56PointsOnAnIPhoneAnd68OnAnIPad() {
        #expect(KeyBar.keyHeight(pad: false) == 56)
        #expect(KeyBar.keyHeight(pad: true) == 68)
        // Never under the 44 points Apple's guidelines name for a touch target.
        #expect(KeyBar.keyHeight(pad: false) >= 44)
    }

    @Test func theRoomIsTheGapTheKeysAndTheMarginAboveTheBand() {
        let phone: CGFloat = 72
        let tablet: CGFloat = 84
        #expect(KeyBar.room(pad: false) == phone)
        #expect(KeyBar.room(pad: true) == tablet)
    }

    @Test func theBarSitsAtLeastTwelvePointsAboveTheHomeIndicatorsBand() {
        for (safe, pad) in [(iPhone15ProMax.safeArea, false), (iPadAir.safeArea, true)] {
            let bar = KeyBar.frame(safeArea: safe, pad: pad)
            #expect(bar.width == safe.width)
            #expect(bar.height == KeyBar.keyHeight(pad: pad))
            #expect(safe.maxY - bar.maxY == KeyBar.margin)
            #expect(KeyBar.margin >= 12)
        }
    }

    @Test func androidGivesWayByTheBarsRoomOnTheDevicesOfTheRound() {
        // The iPhone 15 Pro Max: Android 430 x 826 from the top of the whole screen.
        let phone = KeyBar.guest(rect(0, 0, 430, 932), safeArea: iPhone15ProMax.safeArea, pad: false)
        #expect(phone == rect(0, 0, 430, 826))
        // The iPad Air 11-inch, upright: 820 x 1076.
        let tablet = KeyBar.guest(rect(0, 0, 820, 1180), safeArea: iPadAir.safeArea, pad: true)
        #expect(tablet == rect(0, 0, 820, 1076))
        // The safe-area choice: from the top of the safe area.
        let safe = KeyBar.guest(iPhone15ProMax.safeArea, safeArea: iPhone15ProMax.safeArea, pad: false)
        #expect(safe == rect(0, 59, 430, 767))
    }

    @Test func aRectangleThatEndsHigherIsLeftAlone() {
        let higher = rect(0, 0, 430, 400)
        #expect(KeyBar.guest(higher, safeArea: iPhone15ProMax.safeArea, pad: false) == higher)
        let exactly = rect(0, 0, 430, 826)
        #expect(KeyBar.guest(exactly, safeArea: iPhone15ProMax.safeArea, pad: false) == exactly)
    }

    @Test func aRectangleNeverGetsANegativeHeight() {
        let squeezed = rect(0, 880, 430, 40)
        #expect(KeyBar.guest(squeezed, safeArea: iPhone15ProMax.safeArea, pad: false).height == 0)
    }

    @Test func theRoomFollowsTheSafeAreaTurnedOnItsSide() {
        let bar = KeyBar.frame(safeArea: iPhone15ProMaxTurned.safeArea, pad: false)
        #expect(bar == rect(59, 396 - 12 - 56, 814, 56))
        let guest = KeyBar.guest(rect(0, 0, 932, 430), safeArea: iPhone15ProMaxTurned.safeArea, pad: false)
        #expect(guest == rect(0, 0, 932, 324))
    }
}

struct KeyBarKeysTests {
    @Test func androidsBarIsBackHomeOverviewVolumeSettingsAndPower() {
        #expect(KeyBar.keys(recovery: false) == [.back, .home, .overview, .volume, .settings, .power])
    }

    @Test func recoverysBarIsPowerUpDownAndSettings() {
        #expect(KeyBar.keys(recovery: true) == [.power, .up, .down, .settings])
    }

    @Test func theKeysAreEquallyWideAndPowerIsLastWithTwelvePointsBeforeIt() {
        let bar = KeyBar.frame(safeArea: iPhone15ProMax.safeArea, pad: false)
        let frames = KeyBar.keyFrames(in: bar, recovery: false)
        #expect(frames.map(\.key) == KeyBar.keys(recovery: false))
        let widths = Set(frames.map { $0.frame.width.rounded(.toNearestOrEven) })
        #expect(widths.count == 1)
        for frame in frames {
            #expect(frame.frame.minY == bar.minY)
            #expect(frame.frame.height == 56)
        }
        for index in 1..<frames.count {
            let between = frames[index].frame.minX - frames[index - 1].frame.maxX
            let power = frames[index].key == .power
            // The 12 points before Power and the 4 between the others, as the device round tested them.
            let expected: CGFloat = power ? 12 : 4
            #expect(between == expected, "\(frames[index].key)")
        }
        #expect(frames.last?.key == .power)
        #expect(frames.first?.frame.minX == bar.minX + KeyBar.sidePadding)
        #expect(abs((frames.last?.frame.maxX ?? 0) - (bar.maxX - KeyBar.sidePadding)) < 0.001)
    }

    @Test func eachKeyIsWideEnoughToTouchOnTheNarrowestPhone() {
        let narrow = rect(0, 0, 320, 56)
        let frames = KeyBar.keyFrames(in: narrow, recovery: false)
        for frame in frames { #expect(frame.frame.width >= 44, "\(frame.key)") }
    }

    @Test func recoverysFramesPutPowerFirstWithTheGapAfterIt() {
        let bar = KeyBar.frame(safeArea: iPhone15ProMax.safeArea, pad: false)
        let frames = KeyBar.keyFrames(in: bar, recovery: true)
        #expect(frames.map(\.key) == [.power, .up, .down, .settings])
        let power: CGFloat = 12
        let between: CGFloat = 4
        #expect(frames[1].frame.minX - frames[0].frame.maxX == power)
        #expect(frames[2].frame.minX - frames[1].frame.maxX == between)
        #expect(frames[3].frame.minX - frames[2].frame.maxX == between)
    }

    @Test func theFramesDoNotOverlapAndStayInsideTheBar() {
        for recovery in [false, true] {
            let bar = KeyBar.frame(safeArea: iPadAir.safeArea, pad: true)
            let frames = KeyBar.keyFrames(in: bar, recovery: recovery).map(\.frame)
            for index in 1..<frames.count { #expect(frames[index].minX >= frames[index - 1].maxX) }
            for frame in frames { #expect(bar.contains(frame)) }
        }
    }
}

struct KeyBarEdgesTests {
    @Test func theGuestGivesWayToTheBarInTheWholeScreenOption() throws {
        let with = try layout(iPhone15ProMax, keyBar: true)
        #expect(with.guest == rect(0, 0, 430, 826))
        let without = try layout(iPhone15ProMax, keyBar: false)
        #expect(without.guest == rect(0, 0, 430, 932))
        #expect(with.controls == without.controls)
    }

    @Test func theSafeGuestGivesWayToo() throws {
        let with = try layout(iPhone15ProMax, keyBar: true)
        #expect(with.safeGuest == rect(0, 59, 430, 767))
    }

    @Test func androidIsToldNoBandAndNoBottomCornersForAScreenThatNoLongerReachesThem() throws {
        let with = try layout(iPhone15ProMax, keyBar: true)
        #expect(with.shape.band == nil)
        #expect(with.shape.bottomRadius == 0)
        #expect(with.shape.topRadius == 55)
        let without = try layout(iPhone15ProMax, keyBar: false)
        #expect(without.shape.band != nil)
        #expect(without.shape.bottomRadius == 55)
        // The housing at the top stays.
        #expect(with.shape.top == without.shape.top)
    }

    /// Only what the payload says: the runtime's own exchange still happens whenever the
    /// payload it must tell changes (the whole screen's does), and `EdgesRuntimeTests` checks it.
    @Test func theShapeWithTheBarIsCoveredByTheOneWithoutAndNotTheOtherWayRound() throws {
        let scale = 3.0
        let with = try layout(iPhone15ProMax, keyBar: true).shape.body(pixelsPerPoint: scale)
        let without = try layout(iPhone15ProMax, keyBar: false).shape.body(pixelsPerPoint: scale)
        #expect(without.covers(with))
        #expect(!with.covers(without))
    }

    @Test func anIPadGivesWayToo() throws {
        let with = try layout(iPadAir, keyBar: true)
        #expect(with.guest == rect(0, 0, 820, 1076))
        #expect(with.shape.bottomRadius == 0)
        #expect(with.shape.topRadius == 32)
    }

    @Test func theBottomAreaGivesWayToo() throws {
        let with = try layout(iPhone15ProMax, keyBar: true, area: .bottom)
        #expect(with.guest.maxY <= KeyBar.keysTop(safeArea: iPhone15ProMax.safeArea, pad: false) - KeyBar.gap)
    }

    @Test func theSafeAreaChoiceIsNotOffered() {
        let outcome = GuestEdges.outcome(for: iPhone15ProMax, bottomDeferred: true, area: .safeArea, keyBar: true)
        #expect(outcome == .notOffered)
    }

    @Test func aFoldingDisplayKeepsItsPlanAndTheBarTakesNothingFromIt() throws {
        let size = CGSize(width: 669, height: 951)
        let window = CGRect(origin: .zero, size: size)
        let safe = rect(0, 0, 669, 917)
        let band = rect(0, 455.5, 669, 40)
        let fold = FoldReading(
            window: window, safeArea: safe, hinge: .partiallyOpen, division: .init(frame: band, isActive: true))
        let reading = ScreenReading(
            device: .phone, window: window, safeArea: safe, corners: .uniform(55), cornersWindow: size,
            model: "iPhone19,4", nativeScale: 3, fold: fold)
        let with = try layout(reading, keyBar: true)
        let without = try layout(reading, keyBar: false)
        #expect(with.guest == without.guest)
        #expect(with.shape == without.shape)
    }

    @Test func theNeedCarriesTheBarsRoom() throws {
        let with = try #require(
            GuestEdges.need(for: iPhone15ProMax, bottomDeferred: true, area: .whole, pixelsPerPoint: 3, keyBar: true))
        let without = try #require(
            GuestEdges.need(for: iPhone15ProMax, bottomDeferred: true, area: .whole, pixelsPerPoint: 3))
        #expect(with.layout?.guest == rect(0, 0, 430, 826))
        #expect(without.layout?.guest == rect(0, 0, 430, 932))
        // What was told for the screen without the bar covers what the bar's screen needs.
        #expect(without.payload.covers(with.payload))
    }
}

struct KeyBarRunTests {
    @Test func navigationIsSettledOnceWhenTheBarFirstShowsInARunningGuest() {
        var run = KeyBarRun()
        let phase = Phase.running(.normal)
        // The boot is part of the run, and nothing is asked of Android before it is up.
        run.note(phase: .booting(.normal), voiceOver: true)
        do {
            let asked = run.needsNavigation(phase: .booting(.normal), voiceOver: true)
            #expect(!asked)
        }
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: true)
            #expect(asked)
        }
        // However VoiceOver goes on, it is not asked again: nothing is ever taken back.
        for voiceOver in [true, false, true, false] {
            run.note(phase: phase, voiceOver: voiceOver)
            do {
                let asked = run.needsNavigation(phase: phase, voiceOver: voiceOver)
                #expect(!asked)
            }
        }
    }

    @Test func aRunThatBeginsWithoutVoiceOverAsksNothingUntilTheBarFirstShows() {
        var run = KeyBarRun()
        let phase = Phase.running(.normal)
        run.note(phase: phase, voiceOver: false)
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: false)
            #expect(!asked)
        }
        run.note(phase: phase, voiceOver: true)
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: true)
            #expect(asked)
        }
        for voiceOver in [false, true, false] {
            run.note(phase: phase, voiceOver: voiceOver)
            do {
                let asked = run.needsNavigation(phase: phase, voiceOver: voiceOver)
                #expect(!asked)
            }
        }
    }

    @Test func recoveryAndHomeAskNothingAndAFreshRunAsksAgain() {
        var run = KeyBarRun()
        let phase = Phase.running(.normal)
        run.note(phase: phase, voiceOver: true)
        do {
            let asked = run.needsNavigation(phase: .running(.recovery), voiceOver: true)
            #expect(!asked)
        }
        do {
            let asked = run.needsNavigation(phase: .home, voiceOver: true)
            #expect(!asked)
        }
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: true)
            #expect(asked)
        }
        run.note(phase: .home, voiceOver: false)
        run.note(phase: phase, voiceOver: true)
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: true)
            #expect(asked)
        }
        var recovery = KeyBarRun()
        recovery.note(phase: .running(.recovery), voiceOver: true)
        do {
            let asked = recovery.needsNavigation(phase: .running(.recovery), voiceOver: true)
            #expect(!asked)
        }
    }

    @Test func androidsRestartInsideTheRunKeepsTheSpaceAndAsksOnceMore() {
        var run = KeyBarRun()
        let phase = Phase.running(.normal)
        run.note(phase: phase, voiceOver: true)
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: true)
            #expect(asked)
        }
        run.guestRestarted()
        // The bar stays for the restarted guest, VoiceOver on or off, and it is asked once it is up.
        #expect(run.kept)
        #expect(run.givesRoom(phase: .booting(.normal), voiceOver: false))
        do {
            let asked = run.needsNavigation(phase: .booting(.normal), voiceOver: false)
            #expect(!asked)
        }
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: false)
            #expect(asked)
        }
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: false)
            #expect(!asked)
        }
    }

    @Test func anExchangeThatCameToNothingIsAskedAgainAtTheNextTurn() {
        var run = KeyBarRun()
        let phase = Phase.running(.normal)
        run.note(phase: phase, voiceOver: true)
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: true)
            #expect(asked)
        }
        run.navigationNotSettled()
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: true)
            #expect(asked)
        }
        do {
            let asked = run.needsNavigation(phase: phase, voiceOver: true)
            #expect(!asked)
        }
    }

    @Test func aRestartedGuestThatNeverShowedTheBarDoesNotAsk() {
        var run = KeyBarRun()
        run.note(phase: .running(.normal), voiceOver: false)
        run.guestRestarted()
        #expect(!run.kept)
        do {
            let asked = run.needsNavigation(phase: .running(.normal), voiceOver: false)
            #expect(!asked)
        }
    }

    @Test func aRunThatBeganWithoutVoiceOverHasNoRoomUntilVoiceOverStarts() {
        var run = KeyBarRun()
        run.note(phase: .running(.normal), voiceOver: false)
        #expect(!run.givesRoom(phase: .running(.normal), voiceOver: false))
        #expect(run.givesRoom(phase: .running(.normal), voiceOver: true))
    }

    @Test func onceVoiceOverHasRunInTheRunTheRoomStaysUntilTheRunEnds() {
        var run = KeyBarRun()
        run.note(phase: .running(.normal), voiceOver: true)
        // VoiceOver stops, then starts again: nothing moves.
        for voiceOver in [false, true, false] {
            run.note(phase: .running(.normal), voiceOver: voiceOver)
            #expect(run.givesRoom(phase: .running(.normal), voiceOver: voiceOver))
        }
        run.note(phase: .home, voiceOver: false)
        #expect(!run.givesRoom(phase: .running(.normal), voiceOver: false))
        #expect(!run.kept)
    }

    @Test func aBootIsPartOfTheRunAndBootsAtTheSizeItKeeps() {
        var run = KeyBarRun()
        run.note(phase: .booting(.normal), voiceOver: true)
        #expect(run.givesRoom(phase: .booting(.normal), voiceOver: false))
        #expect(run.givesRoom(phase: .running(.normal), voiceOver: false))
    }

    @Test func recoveryTakesTheRoomToo() {
        var run = KeyBarRun()
        run.note(phase: .running(.recovery), voiceOver: true)
        #expect(run.givesRoom(phase: .running(.recovery), voiceOver: false))
    }

    @Test func homeStatesTheRoomWhileVoiceOverRunsAndKeepsNothing() {
        var run = KeyBarRun()
        run.note(phase: .home, voiceOver: true)
        #expect(run.givesRoom(phase: .home, voiceOver: true))
        #expect(!run.givesRoom(phase: .home, voiceOver: false))
        #expect(!run.kept)
    }

    @Test func aFailedRunTakesNoRoom() {
        var run = KeyBarRun()
        run.note(phase: .running(.normal), voiceOver: true)
        run.note(phase: .failed, voiceOver: true)
        #expect(!run.givesRoom(phase: .failed, voiceOver: true))
        #expect(!run.kept)
    }
}

struct KeyBarCoverTests {
    /// The keys of Android's bar that `covers` leave in the accessibility tree, in a window of `width`
    /// whose safe area ends at 898.
    private func left(width: CGFloat, pad: Bool = false, covers: [CGRect]) -> [KeyBar.Key] {
        let bar = KeyBar.frame(safeArea: CGRect(x: 0, y: 59, width: width, height: 839), pad: pad)
        return KeyBar.keyFrames(in: bar, recovery: false)
            .filter { !KeyBar.isCovered($0.frame, by: covers) }.map(\.key)
    }

    private let six = KeyBar.keys(recovery: false)

    @Test func withTheMessageBarClosedEveryKeyStays() {
        #expect(left(width: 430, covers: []) == six)
    }

    @Test func aDockedKeyboardTakesEveryKey() {
        // The message bar sits on the keyboard, whose top is where the bar's space ends.
        let covers = KeyBar.textBarCovers(
            bar: CGRect(x: 10, y: 431, width: 410, height: 192), spaceBottom: 629, windowBottom: 898, keyboard: nil)
        #expect(left(width: 430, covers: covers) == [])
        // On an iPad too, whose outer keys are beside the message bar.
        let wide = KeyBar.textBarCovers(
            bar: CGRect(x: 137, y: 320, width: 560, height: 180), spaceBottom: 506, windowBottom: 898, keyboard: nil)
        #expect(left(width: 834, pad: true, covers: wide) == [])
    }

    @Test func theMessageBarAloneTakesTheKeysUnderIt() {
        let narrow = KeyBar.textBarCovers(
            bar: CGRect(x: 10, y: 700, width: 410, height: 192), spaceBottom: 898, windowBottom: 898, keyboard: nil)
        #expect(left(width: 430, covers: narrow) == [])
        // An iPad's bar is narrower than the window: the keys beside it stay.
        let wide = KeyBar.textBarCovers(
            bar: CGRect(x: 137, y: 712, width: 560, height: 180), spaceBottom: 898, windowBottom: 898, keyboard: nil)
        #expect(left(width: 834, pad: true, covers: wide) == [.back, .power])
    }

    @Test func anUndockedKeyboardTakesTheKeysItIsOver() {
        let covers = KeyBar.textBarCovers(
            bar: CGRect(x: 137, y: 300, width: 560, height: 180), spaceBottom: 600, windowBottom: 898,
            keyboard: CGRect(x: 0, y: 600, width: 320, height: 298))
        #expect(left(width: 834, pad: true, covers: covers) == [.overview, .volume, .settings, .power])
    }

    /// As measured on an iPad Pro 11, 834 x 1210 points, with the message bar open: the keys' row at 1110, the
    /// bottom safe area from 1190, and the bar's space as the system ended it each time.
    @Test func aFloatingKeyboardTakesOnlyTheKeysItAndTheBarAreOver() {
        let row = CGRect(x: 0, y: 1110, width: 834, height: 68)
        func kept(bar: CGRect?, space: CGFloat, keyboard: CGRect?) -> [KeyBar.Key] {
            let covers = KeyBar.textBarCovers(bar: bar, spaceBottom: space, windowBottom: 1190, keyboard: keyboard)
            return KeyBar.keyFrames(in: row, recovery: false)
                .filter { !KeyBar.isCovered($0.frame, by: covers) }.map(\.key)
        }
        // Docked: the bar sits on the keyboard, at whose top its space ends.
        #expect(kept(bar: CGRect(x: 127, y: 706.5, width: 580, height: 163.5), space: 870, keyboard: nil) == [])
        // Floating, where it first appears: nothing is over the keys, though the space ends a band short.
        #expect(
            kept(
                bar: CGRect(x: 127, y: 534, width: 580, height: 163.5), space: 876.5,
                keyboard: CGRect(x: 0, y: 713, width: 834, height: 333.5)) == six)
        // Floating in the middle: the bar rests at the bottom, over the four keys in its middle.
        #expect(
            kept(
                bar: CGRect(x: 127, y: 1026.5, width: 580, height: 163.5), space: 313.5,
                keyboard: CGRect(x: 0, y: 313.5, width: 834, height: 333.5)) == [.back, .power])
        // The bar closed: nothing of it, or of a keyboard that stays, is told.
        #expect(kept(bar: nil, space: 876.5, keyboard: CGRect(x: 0, y: 900, width: 834, height: 290)) == six)
    }

    @Test func aKeyCountsAsCoveredByItsMiddle() {
        let key = CGRect(x: 100, y: 830, width: 60, height: 56)
        #expect(KeyBar.isCovered(key, by: [CGRect(x: 0, y: 857, width: 400, height: 100)]))
        #expect(!KeyBar.isCovered(key, by: [CGRect(x: 0, y: 859, width: 400, height: 100)]))
    }
}

struct KeyBarOverviewTests {
    @Test func overviewIsLinuxsAppSelectKey() {
        #expect(GuestKey.overview.rawValue == 580)
        #expect(GuestKey(rawValue: 580) == .overview)
    }

    /// The bar presses that key, and Android takes it as Overview only by the key device's own layout,
    /// which the system image installs.
    @Test func androidsLayoutOfTheKeyDeviceMapsItToAppSwitch() throws {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "android/lineage-24/overlay/input/Vendor_1af4_Product_0002.kl")
        let lines = try String(contentsOf: url, encoding: .utf8).split(separator: "\n").map {
            $0.split(whereSeparator: \.isWhitespace).map(String.init)
        }
        #expect(lines.contains(["key", String(GuestKey.overview.rawValue), "APP_SWITCH"]))
    }

    @Test func theOtherKeysKeepTheirCodes() {
        #expect(GuestKey.power.rawValue == 116)
        #expect(GuestKey.volumeUp.rawValue == 115)
        #expect(GuestKey.volumeDown.rawValue == 114)
        #expect(GuestKey.back.rawValue == 158)
        #expect(GuestKey.home.rawValue == 172)
        #expect(Set(GuestKey.allCases.map(\.rawValue)).count == GuestKey.allCases.count)
    }
}
