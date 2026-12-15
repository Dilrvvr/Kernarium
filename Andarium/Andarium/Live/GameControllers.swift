// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
@preconcurrency import GameController

typealias GameControllers = GuestGameControllers

extension GuestGameControllers {
    convenience init(
        player: any HapticPlayer, engines: GameControllerEngines, opener: any GuestStreamOpener = GamepadConnector(),
        center: NotificationCenter = .default,
        discover: @escaping @Sendable () -> [GCController] = { GCController.controllers() },
        include: @escaping @Sendable (GCController) -> Bool = { _ in true },
        readBattery: @escaping @Sendable (GCController) -> GamepadBattery = { GamepadInputMapper.battery($0.battery) },
        batteryInterval: DispatchTimeInterval = .seconds(30),
        readState: @escaping @Sendable (GCControllerLiveInput) -> GamepadState? = { live in
            live.nextInputState().map { GamepadInputMapper.state(GamepadReading(state: $0)) }
        },
        retryDelay: DispatchTimeInterval = .seconds(1),
        wake: @escaping @Sendable () -> Void = { kernarium_runtime_loader_wake_for_input() }
    ) {
        self.init(
            player: player, engines: engines, opener: opener, takesSystemGestures: true,
            log: { GamepadDiagnostics.note($0) }, center: center, discover: discover, include: include,
            readBattery: readBattery, batteryInterval: batteryInterval, readState: readState,
            retryDelay: retryDelay, wake: wake)
    }
}

/// What the game controllers say about themselves, in the development builds only.
nonisolated enum GamepadDiagnostics {
    static func note(_ text: @autoclosure () -> String) {
        print("Andarium: \(text())")
    }
}
