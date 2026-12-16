// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import GuestHostCore

struct GamepadHomeClaimTests {
    private let home = GamepadState(buttons: [.mode])
    private let homeAndA = GamepadState(buttons: [.mode, .south])
    private let none = GamepadState()

    @Test func theGuestHasHomeWhileNothingClaimsIt() {
        var claim = GamepadHomeClaim()
        for state in [home, homeAndA, none] {
            let routed = claim.route(state, controller: 1)
            #expect(routed.state == state)
            #expect(!routed.pressed)
        }
    }

    @Test func aPressThatBeginsWhileClaimedIsTakenFromTheGuestToItsEnd() {
        var claim = GamepadHomeClaim()
        claim.setClaimed(true)
        let first = claim.route(home, controller: 1)
        #expect(first.pressed)
        #expect(first.state == none, "Android sees no Home")
        // Held, and another button pressed on top: the guest sees that button only, and the press is not new.
        let held = claim.route(homeAndA, controller: 1)
        #expect(!held.pressed)
        #expect(held.state == GamepadState(buttons: [.south]))
        // Still held after the claim ended: still the application's.
        claim.setClaimed(false)
        let later = claim.route(home, controller: 1)
        #expect(!later.pressed)
        #expect(later.state == none)
        // Released: the guest sees nothing, and the next press is the guest's.
        #expect(claim.route(none, controller: 1).state == none)
        let next = claim.route(home, controller: 1)
        #expect(!next.pressed)
        #expect(next.state == home)
    }

    @Test func aPressThatBeganBeforeTheClaimStaysTheGuests() {
        var claim = GamepadHomeClaim()
        #expect(claim.route(home, controller: 1).state == home)
        claim.setClaimed(true)
        let held = claim.route(home, controller: 1)
        #expect(!held.pressed)
        #expect(held.state == home, "Android has the press and will see its release")
        #expect(claim.route(none, controller: 1).state == none)
        #expect(claim.route(home, controller: 1).pressed, "the next press is taken")
    }

    @Test func eachControllerIsItsOwn() {
        var claim = GamepadHomeClaim()
        claim.setClaimed(true)
        #expect(claim.route(home, controller: 1).pressed)
        #expect(claim.route(home, controller: 2).pressed)
        claim.forget(controller: 1)
        #expect(claim.route(home, controller: 1).pressed, "a controller that came again is new")
        #expect(claim.route(none, controller: 2).state == none)
        #expect(claim.route(home, controller: 2).pressed)
    }

    @Test func aStateWithoutHomeIsNeverChanged() {
        var claim = GamepadHomeClaim()
        claim.setClaimed(true)
        let state = GamepadState(buttons: [.south, .start], directions: [.up], leftStick: GamepadStick(x: 0.5, y: 0))
        let routed = claim.route(state, controller: 3)
        #expect(routed.state == state)
        #expect(!routed.pressed)
    }
}
