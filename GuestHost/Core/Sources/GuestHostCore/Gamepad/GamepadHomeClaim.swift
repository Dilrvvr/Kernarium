// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Who has the Home button of a controller. The guest has it, except while the
/// application claims it for a question of its own on the screen: a press that
/// begins then is the application's, never the guest's, and stays the
/// application's until the button comes up, so Android sees neither a press
/// nor a release it did not start. A press that began before the claim is the
/// guest's to the end.
public struct GamepadHomeClaim: Sendable {
    public private(set) var claimed = false
    /// The controllers whose Home button is down in their last reading.
    private var down: Set<Int> = []
    /// The controllers whose Home press the application took.
    private var taken: Set<Int> = []

    public init() {}

    public mutating func setClaimed(_ value: Bool) { claimed = value }

    /// A reading of controller `id`, as it is to be passed on, and whether it
    /// began a press the application takes now.
    public mutating func route(_ state: GamepadState, controller id: Int) -> (state: GamepadState, pressed: Bool) {
        guard state.buttons.contains(.mode) else {
            down.remove(id)
            taken.remove(id)
            return (state, false)
        }
        var pressed = false
        if down.insert(id).inserted, claimed {
            taken.insert(id)
            pressed = true
        }
        guard taken.contains(id) else { return (state, false) }
        var passed = state
        passed.buttons.remove(.mode)
        return (passed, pressed)
    }

    /// The controller is gone: nothing of it is remembered.
    public mutating func forget(controller id: Int) {
        down.remove(id)
        taken.remove(id)
    }
}
