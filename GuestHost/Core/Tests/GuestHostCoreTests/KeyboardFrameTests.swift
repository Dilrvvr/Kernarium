// SPDX-License-Identifier: GPL-2.0-or-later

import CoreGraphics
import Testing
@testable import GuestHostCore

// What the frame of a keyboard notification says about the keyboard
// (`KeyboardFrame`). The frames are what an 11-inch iPad Simulator reports in
// portrait (834 x 1210, iOS 27.2): a docked keyboard of 340 points, the
// shortcut bar of 69 points over a hardware keyboard, the hidden one, and the
// floating keyboard 334 x 335, which is its keys with a suggestion row of about
// 45 points above and a handle of about 63 below.
struct KeyboardFrameTests {
    private let screen = CGRect(x: 0, y: 0, width: 834, height: 1210)
    private let phone = CGRect(x: 0, y: 0, width: 390, height: 844)

    // MARK: Which keyboards count as what

    @Test func aDockedKeyboardIsDockedOnAnIPadAndAPhone() {
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 870, width: 834, height: 340), screen: screen) == .docked)
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 544, width: 390, height: 300), screen: phone) == .docked)
        // The smallest keyboard of a phone held sideways is more than the bar's height.
        let sideways = CGRect(x: 0, y: 0, width: 844, height: 390)
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 190, width: 844, height: 200), screen: sideways) == .docked)
    }

    @Test func theShortcutBarOverAHardwareKeyboardIsABarWithNoKeys() {
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 1141, width: 834, height: 69), screen: screen) == .bar)
        // The same bar on the phone and turned.
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 775, width: 390, height: 69), screen: phone) == .bar)
        let landscape = CGRect(x: 0, y: 0, width: 1210, height: 834)
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 765, width: 1210, height: 69), screen: landscape) == .bar)
    }

    @Test func aHiddenKeyboardHasNoFrameHoweverTheSystemSaysIt() {
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 1210, width: 834, height: 0), screen: screen) == .none)
        // A floating keyboard that goes reports an empty frame at the origin.
        #expect(KeyboardFrame(endFrame: .zero, screen: screen) == .none)
    }

    @Test func aDockedKeyboardThatGoesEndsBelowTheScreenAndStaysDocked() {
        // The frame a docked keyboard's will-hide reports: its own size, below the screen.
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 1210, width: 834, height: 340), screen: screen) == .docked)
    }

    @Test func aFloatingKeyboardIsUndocked() {
        let floating = CGRect(x: 250, y: 711.5, width: 334, height: 335)
        #expect(KeyboardFrame(endFrame: floating, screen: screen) == .undocked)
        // Parked on the bottom edge it is still not docked: it does not span the screen.
        #expect(KeyboardFrame(endFrame: CGRect(x: 40, y: 880, width: 334, height: 330), screen: screen) == .undocked)
        // A floating keyboard as short as the bar is still not docked.
        #expect(KeyboardFrame(endFrame: CGRect(x: 250, y: 1100, width: 334, height: 60), screen: screen) == .undocked)
    }

    @Test func aKeyboardDetachedFromTheBottomOrSplitAndRaisedIsUndocked() {
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 640, width: 834, height: 340), screen: screen) == .undocked)
    }

    @Test func theScreenTurnedKeepsTheSameRules() {
        let landscape = CGRect(x: 0, y: 0, width: 1210, height: 834)
        #expect(KeyboardFrame(endFrame: CGRect(x: 0, y: 494, width: 1210, height: 340), screen: landscape) == .docked)
        #expect(KeyboardFrame(endFrame: CGRect(x: 400, y: 300, width: 334, height: 335), screen: landscape) == .undocked)
    }

    // MARK: The frame the text bar avoids

    @Test func onlyAnUndockedKeyboardReportsItsFrame() {
        #expect(KeyboardFrame.undockedFrame(CGRect(x: 0, y: 870, width: 834, height: 340), screen: screen) == nil)
        #expect(KeyboardFrame.undockedFrame(CGRect(x: 0, y: 1141, width: 834, height: 69), screen: screen) == nil)
        #expect(KeyboardFrame.undockedFrame(.zero, screen: screen) == nil)
        let floating = CGRect(x: 250, y: 711.5, width: 334, height: 335)
        #expect(KeyboardFrame.undockedFrame(floating, screen: screen) == floating)
    }
}
