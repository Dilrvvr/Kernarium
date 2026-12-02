// SPDX-License-Identifier: GPL-2.0-or-later

#if ANDARIUM_BLUETOOTH

import AndariumCore
import CoreBluetooth
import Foundation

/// What iOS says about Andarium's use of the device's Bluetooth. Reading the access never shows a prompt and never
/// makes a manager; only `request` can bring up iOS's question, and the person's turning Bluetooth on is what calls it.
/// The Simulator has no radio: the access is `unavailable`, `request` answers so at once, and no Core Bluetooth call is
/// made at all.
@MainActor
final class SystemBluetoothSource: BluetoothAccessSource {
    #if targetEnvironment(simulator)

    var access: BluetoothAccess { .unavailable }

    func request(_ answered: @escaping @MainActor @Sendable (BluetoothAccess) -> Void) {
        answered(.unavailable)
    }

    #else

    var access: BluetoothAccess { BluetoothAccess(RadioMapping.currentAuthorization, available: true) }

    /// The question that is on screen: the one manager made to raise it, and everyone waiting for its answer.
    private var question: Question?

    /// Asks the person, which iOS does only while they have not answered before: a manager is made, with the power
    /// alert off (nothing is shared yet, so a powered-off radio is not the person's concern), whose first state update
    /// after the answer says what was answered. Where the person has answered already, the answer is the current
    /// access and no manager is made. A request that comes while a question is on screen joins it.
    func request(_ answered: @escaping @MainActor @Sendable (BluetoothAccess) -> Void) {
        guard access == .notDetermined else {
            answered(access)
            return
        }
        if let question {
            question.waiting.append(answered)
            return
        }
        let question = Question { [weak self] access in
            guard let self, let finished = self.question else { return }
            self.question = nil
            for answered in finished.waiting { answered(access) }
        }
        question.waiting = [answered]
        self.question = question
        question.start()
    }

    /// The one manager that raises iOS's question, and the people who wait for its answer. It lets the manager go as it
    /// answers.
    private final class Question: NSObject, CBCentralManagerDelegate {
        var waiting: [@MainActor @Sendable (BluetoothAccess) -> Void] = []
        private var manager: CBCentralManager?
        private let finished: @MainActor (BluetoothAccess) -> Void

        init(finished: @escaping @MainActor (BluetoothAccess) -> Void) {
            self.finished = finished
        }

        func start() {
            manager = CBCentralManager(
                delegate: self, queue: .main, options: [CBCentralManagerOptionShowPowerAlertKey: false])
        }

        nonisolated func centralManagerDidUpdateState(_ central: CBCentralManager) {
            MainActor.assumeIsolated {
                // iOS has not been answered yet: the update does not say what was answered.
                let access = BluetoothAccess(RadioMapping.currentAuthorization, available: true)
                guard access != .notDetermined, manager != nil else { return }
                manager?.delegate = nil
                manager = nil
                finished(access)
            }
        }
    }

    #endif
}

#endif
