// SPDX-License-Identifier: GPL-2.0-or-later

import Testing
@testable import GuestHostCore

/// iOS gives a controller's motor the square of the strength it is asked for, so the tones ask for the square root
/// of the guest's level and the motor gets the level.
struct GamepadRumbleTests {
    @Test(arguments: [Float(0), 0.125, 0.5, 1])
    func theStrengthAskedOfIOSIsTheSquareRootOfTheLevel(_ level: Float) {
        let handles = GamepadRumble.tones(slot: 0, haptics: .handles, rumble: .init(strong: level, weak: level))
        let single = GamepadRumble.tones(slot: 0, haptics: .single, rumble: .init(strong: level, weak: level / 2))
        #expect(handles.map(\.intensity) == [level.squareRoot(), level.squareRoot()])
        #expect(single.map(\.intensity) == [level.squareRoot()])
        // What the motor gets is the level.
        for tone in handles + single { #expect(abs(tone.intensity * tone.intensity - level) < 0.0001) }
    }
}
