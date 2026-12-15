// SPDX-License-Identifier: GPL-2.0-or-later

import CoreGraphics
import Testing

@testable import AndariumCore

struct DisplayScaleLaunchTests {
    private func launch(_ settings: [LaunchOverrides.Setting: String]) -> LaunchOverrides {
        LaunchOverrides(processorCount: 6) { settings[$0] }
    }

    @Test func theLaunchStatesNativeOrANumber() {
        #expect(launch([.displayScale: "native"]).displayScale == .native)
        #expect(launch([.displayScale: "Native"]).displayScale == .native)
        #expect(launch([.displayScale: "1"]).displayScale == .factor(1))
        #expect(launch([.displayScale: "1.5"]).displayScale == .factor(1.5))
        #expect(launch([.displayScale: "2.61"]).displayScale == .factor(2.61))
        #expect(launch([:]).displayScale == nil)
    }

    @Test func aValueThatIsNoScaleIsIgnored() {
        for bad in ["", "0", "-1", "sharpest", "1,5", "99", "nan"] {
            #expect(launch([.displayScale: bad]).displayScale == nil, "\(bad)")
            #expect(launch([.displayScale: bad]).isEmpty, "\(bad)")
        }
    }

    @Test func theEarlierRetinaNameIsReadWhereTheScaleIsNotStated() {
        #expect(launch([.retinaMode: "1"]).displayScale == .native)
        #expect(launch([.retinaMode: "0"]).displayScale == .points)
        #expect(launch([.retinaMode: "2"]).displayScale == nil)
        // The scale, where stated, is the one.
        #expect(launch([.displayScale: "2", .retinaMode: "1"]).displayScale == .factor(2))
        // A scale that is unreadable leaves the earlier name's value.
        #expect(launch([.displayScale: "x", .retinaMode: "0"]).displayScale == .points)
    }

    @Test func aLaunchThatStatesTheScaleIsAHarnessLaunch() {
        #expect(!launch([.displayScale: "native"]).isEmpty)
        #expect(!launch([.retinaMode: "1"]).isEmpty)
    }
}

struct SessionDisplayAreaTests {
    @Test func anIPhoneKeepsItsSensorHousingAndAnIPadGivesTheBarsRowToTheDisplay() {
        // iPhone 18 Pro: 402 x 874 pt; the island is 62 and the home indicator 34.
        let phone = SessionDisplayArea.size(
            home: CGSize(width: 402, height: 778), topInset: 62, bottomInset: 34, isPhone: true)
        #expect(phone == CGSize(width: 402, height: 778))
        // iPad Pro 11-inch in portrait: the status bar's 24 points go to the display.
        let pad = SessionDisplayArea.size(
            home: CGSize(width: 834, height: 1166), topInset: 24, bottomInset: 20, isPhone: false)
        #expect(pad == CGSize(width: 834, height: 1190))
    }

    @Test func aWindowHasNoBarToGive() {
        let window = SessionDisplayArea.size(
            home: CGSize(width: 600, height: 760), topInset: 0, bottomInset: 0, isPhone: false)
        #expect(window == CGSize(width: 600, height: 760))
    }

    @Test func aPhoneWithAHomeButtonGivesItsBarToTheDisplay() {
        let phone = SessionDisplayArea.size(
            home: CGSize(width: 375, height: 647), topInset: 20, bottomInset: 0, isPhone: true)
        #expect(phone == CGSize(width: 375, height: 667))
    }
}
