// SPDX-License-Identifier: GPL-2.0-or-later
import Testing
@testable import Kernarium

/// When the guest has the hardware keyboard: while it runs, its display is in
/// front and nothing of the application's own is over it.
struct GuestKeyFocusTests {
    private let clear = GuestKeyFocus(guestRuns: true, displayInFront: true, settingsOpen: false, pausedForSpace: false)

    @Test
    func theGuestHasTheKeysWhileItRunsInFrontOfNothing() {
        #expect(clear.guestHasKeys)
    }

    @Test
    func aGuestThatDoesNotRunHasNoKeys() {
        var focus = clear
        focus.guestRuns = false
        #expect(!focus.guestHasKeys)
    }

    @Test
    func theSerialConsoleInFrontTakesTheKeys() {
        var focus = clear
        focus.displayInFront = false
        #expect(!focus.guestHasKeys)
    }

    @Test
    func theSettingsSheetTakesTheKeys() {
        var focus = clear
        focus.settingsOpen = true
        #expect(!focus.guestHasKeys)
    }

    @Test
    func theScreenOfAGuestPausedForSpaceTakesTheKeys() {
        var focus = clear
        focus.pausedForSpace = true
        #expect(!focus.guestHasKeys)
    }
}
