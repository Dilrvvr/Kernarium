// SPDX-License-Identifier: GPL-2.0-or-later

import CoreGraphics
import Testing
@testable import AndariumCore

// Where the text message bar goes while the iPad's keyboard is not docked
// (`TextBarKeyboard`). The frames are what an 11-inch iPad Simulator reports
// in portrait (834 x 1210, iOS 27.2): a docked keyboard of 340 points, the
// hidden one, and the floating keyboard 334 x 335, which is its keys with a
// suggestion row of about 45 points above and a handle of about 63 below.
struct TextBarKeyboardTests {
    private let screen = CGRect(x: 0, y: 0, width: 834, height: 1210)

    // MARK: Which keyboards count as undocked

    @Test func aDockedKeyboardIsTheSafeAreasAndReportsNoFrame() {
        #expect(TextBarKeyboard.undockedFrame(CGRect(x: 0, y: 870, width: 834, height: 340), screen: screen) == nil)
        // The shortcut bar an iPad shows over a hardware keyboard is docked too.
        #expect(TextBarKeyboard.undockedFrame(CGRect(x: 0, y: 1141, width: 834, height: 69), screen: screen) == nil)
        // An iPhone's keyboard is always docked.
        let phone = CGRect(x: 0, y: 0, width: 390, height: 844)
        #expect(TextBarKeyboard.undockedFrame(CGRect(x: 0, y: 544, width: 390, height: 300), screen: phone) == nil)
    }

    @Test func aHiddenKeyboardReportsNoFrameHoweverTheSystemSaysIt() {
        #expect(TextBarKeyboard.undockedFrame(CGRect(x: 0, y: 1210, width: 834, height: 0), screen: screen) == nil)
        // A floating keyboard that goes reports an empty frame at the origin.
        #expect(TextBarKeyboard.undockedFrame(.zero, screen: screen) == nil)
    }

    @Test func aFloatingKeyboardReportsItsFrame() {
        let floating = CGRect(x: 250, y: 711.5, width: 334, height: 335)
        #expect(TextBarKeyboard.undockedFrame(floating, screen: screen) == floating)
        // Parked on the bottom edge it is still not docked: it does not span the screen.
        let parked = CGRect(x: 40, y: 880, width: 334, height: 330)
        #expect(TextBarKeyboard.undockedFrame(parked, screen: screen) == parked)
    }

    @Test func aKeyboardDetachedFromTheBottomOrSplitAndRaisedReportsItsFrame() {
        let detached = CGRect(x: 0, y: 640, width: 834, height: 340)
        #expect(TextBarKeyboard.undockedFrame(detached, screen: screen) == detached)
    }

    @Test func theScreenTurnedKeepsTheSameRules() {
        let landscape = CGRect(x: 0, y: 0, width: 1210, height: 834)
        #expect(TextBarKeyboard.undockedFrame(CGRect(x: 0, y: 494, width: 1210, height: 340), screen: landscape) == nil)
        let floating = CGRect(x: 400, y: 300, width: 334, height: 335)
        #expect(TextBarKeyboard.undockedFrame(floating, screen: landscape) == floating)
    }

    // MARK: How far the bar rises

    /// The overlay as the iPad Simulator lays it out while the keyboard floats and the overlay
    /// keeps nothing for it: 580 wide (the bar and its margins), centred, and the screen's height
    /// less the home indicator's 20 points.
    private let container = CGSize(width: 580, height: 1190)
    private let bar: CGFloat = 170

    @Test func noKeyboardOrAnEmptyOneLeavesTheBarWhereItIs() {
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: nil) == 0)
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: .zero) == 0)
        #expect(TextBarKeyboard.lift(container: .zero, bar: bar, keyboard: CGRect(x: 0, y: 0, width: 300, height: 300)) == 0)
        #expect(TextBarKeyboard.lift(container: container, bar: 0, keyboard: CGRect(x: 0, y: 700, width: 300, height: 300)) == 0)
    }

    @Test func aKeyboardOverTheBarLiftsItsBottomEdgeToTheKeyboardsTop() {
        // The floating keyboard of the Simulator at its default place, in the overlay's space
        // (the overlay starts 127 points in).
        let keyboard = CGRect(x: 123, y: 697.5, width: 334, height: 349)
        let lift = TextBarKeyboard.lift(container: container, bar: bar, keyboard: keyboard)
        #expect(lift == 1190 - 697.5)
        // The bar's bottom is then the keyboard's top, so nothing of the bar is under it.
        #expect(container.height - lift == keyboard.minY)
    }

    @Test func aKeyboardWhoseHandleAloneReachesTheBarLiftsIt() {
        // The keys end above the bar; the handle under them does not.
        let keys = CGRect(x: 130, y: 760, width: 320, height: 227)
        let keyboard = CGRect(x: 123, y: keys.minY - 46, width: 334, height: 46 + keys.height + 63)
        #expect(keys.maxY < container.height - bar)
        #expect(keyboard.maxY > container.height - bar)
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: keyboard) == container.height - keyboard.minY)
    }

    @Test func aKeyboardThatDoesNotReachTheBarWhereItRestsMovesNothing() {
        // Beside it: the overlay is 580 wide.
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: CGRect(x: 600, y: 900, width: 300, height: 300)) == 0)
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: CGRect(x: -400, y: 900, width: 300, height: 300)) == 0)
        // Above it: the bar is the bottom 170 points of the overlay, from 1020. One that ends on that edge only touches.
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: CGRect(x: 123, y: 600, width: 334, height: 349)) == 0)
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: CGRect(x: 123, y: 671, width: 334, height: 349)) == 0)
        // Below it: under the overlay's bottom.
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: CGRect(x: 123, y: 1190, width: 334, height: 300)) == 0)
    }

    @Test func aKeyboardOverOnlyTheBarsEdgeLiftsItJustClearOfIt() {
        // It covers the bar's top edge only, from above: the bar still rises to the keyboard's top.
        let keyboard = CGRect(x: 123, y: 681, width: 334, height: 350)
        let lift = TextBarKeyboard.lift(container: container, bar: bar, keyboard: keyboard)
        #expect(container.height - lift == keyboard.minY)
    }

    @Test func aKeyboardThatLeavesRoomForTheWholeBarAboveItIsTheMostTheBarRises() {
        // The keyboard's top is exactly the bar's height from the overlay's top: the bar fills the room above it.
        let keyboard = CGRect(x: 123, y: bar, width: 334, height: 900)
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: keyboard) == container.height - bar)
    }

    @Test func aKeyboardWithNoRoomForTheWholeBarAboveItLeavesTheBarWhereItRests() {
        // Landscape on a short window, or the keyboard dragged to the top: the bar is under the keyboard
        // wherever it goes above, so it stays at the bottom and never goes off the top.
        let small = CGSize(width: 580, height: 400)
        #expect(TextBarKeyboard.lift(container: small, bar: bar, keyboard: CGRect(x: 0, y: 50, width: 580, height: 300)) == 0)
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: CGRect(x: 123, y: bar - 1, width: 334, height: 900)) == 0)
        // A keyboard that starts above the overlay.
        #expect(TextBarKeyboard.lift(container: container, bar: bar, keyboard: CGRect(x: 123, y: -5, width: 334, height: 1100)) == 0)
    }

    @Test func aKeyboardParkedAtTheTopWithTheBarClearOfItMovesNothing() {
        // Landscape, 1210 x 834 less the home indicator, the keyboard at its highest: it ends at 330.
        let landscape = CGSize(width: 580, height: 814)
        #expect(TextBarKeyboard.lift(container: landscape, bar: bar, keyboard: CGRect(x: 363, y: -5, width: 334, height: 335)) == 0)
    }

    @Test func aBarTallerThanTheOverlayIsNeverLifted() {
        #expect(TextBarKeyboard.lift(container: CGSize(width: 580, height: 100), bar: 170, keyboard: CGRect(x: 0, y: 10, width: 580, height: 90)) == 0)
    }

    @Test func theBarIsNeverLeftWhereTheKeyboardCoversItIfItCouldGoClearOfIt() {
        // Every keyboard place on a coarse grid, in the portrait and the landscape overlay: the bar either
        // rests, or it is wholly inside the overlay and wholly clear of the keyboard.
        for size in [container, CGSize(width: 580, height: 814), CGSize(width: 580, height: 400)] {
            for x in stride(from: CGFloat(-300), through: 700, by: 100) {
                for y in stride(from: CGFloat(-100), through: size.height, by: 37) {
                    let keyboard = CGRect(x: x, y: y, width: 334, height: 349)
                    let lift = TextBarKeyboard.lift(container: size, bar: bar, keyboard: keyboard)
                    #expect(lift >= 0 && lift <= max(0, size.height - bar))
                    guard lift > 0 else { continue }
                    let moved = CGRect(x: 0, y: size.height - lift - bar, width: size.width, height: bar)
                    #expect(moved.minY >= 0)
                    #expect(!moved.intersects(keyboard))
                }
            }
        }
    }
}
