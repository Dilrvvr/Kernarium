// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// Whether this build has Bluetooth for the guest: the `ANDARIUM_BLUETOOTH`
/// condition, which every configuration of the application sets
/// (`BLUETOOTH_CONDITION` in `Config/Andarium.xcconfig`). The row, the model
/// and the words exist in every build (so every build extracts the same
/// strings); only the row's presence follows this.
enum BluetoothFeature {
    static let compiledIn: Bool = {
        #if ANDARIUM_BLUETOOTH
        true
        #else
        false
        #endif
    }()
}

extension BluetoothFeature {
    /// Whether Home offers the Bluetooth switch: the build has Bluetooth and
    /// the Android release this copy carries names it
    /// (`ReleaseBootOptions.bluetooth`).
    static func offered(byRelease releaseNamesIt: Bool, compiledIn: Bool = BluetoothFeature.compiledIn) -> Bool {
        compiledIn && releaseNamesIt
    }
}

/// What the system says about Andarium's use of the device's Bluetooth, and the
/// one call that can ask. The device application reads iOS; a test gives its
/// own.
@MainActor
protocol BluetoothAccessSource {
    /// The access now: `unavailable` when the device has no Bluetooth to
    /// share. Reading it never shows a prompt and never creates a manager.
    var access: BluetoothAccess { get }
    /// Asks the person, which iOS does only while they have not answered
    /// before; otherwise it answers with what they said.
    func request(_ answered: @escaping @MainActor @Sendable (BluetoothAccess) -> Void)
}

/// The Bluetooth setting's conversation with the system: turning it on asks
/// iOS at once, the first time; an answer, or access the person gave or took
/// away in Settings, goes to the model, which keeps the switch. Nothing tells
/// the guest: Bluetooth is read once, when the guest starts.
@MainActor
final class BluetoothController {
    private weak var model: AppModel?
    private let source: any BluetoothAccessSource

    init(model: AppModel, source: any BluetoothAccessSource) {
        self.model = model
        self.source = source
        model.bluetoothAccess = source.access
    }

    /// The switch changed, and the model has stored the choice.
    func setOn(_ on: Bool) {
        let access = source.access
        model?.bluetoothAccessChanged(access)
        guard on, access == .notDetermined else { return }
        source.request { [weak self] answer in self?.model?.bluetoothAccessChanged(answer) }
    }

    /// Looks at the permission again: at launch, whenever Andarium becomes
    /// active (the person may have changed it in Settings) and as a start
    /// reads it.
    func refresh() {
        model?.bluetoothAccessChanged(source.access)
    }
}

/// The words of the Bluetooth setting: the row's note, its alerts and the hints
/// VoiceOver adds. They are one place so the text can change without touching
/// the logic.
enum BluetoothWords {
    /// The row's name: Bluetooth Low Energy, so that nobody takes the row for
    /// the classic Bluetooth of speakers and headphones.
    static let title = String(localized: "Bluetooth LE")
    /// The line under the row's title while it can be used, on or off.
    static let note = String(localized: "Only Bluetooth Low Energy devices that don\u{2019}t need pairing.")
    static let denied = String(localized: "Not allowed in Settings")
    static let restricted = String(localized: "Restricted on this device")
    static let unavailable = String(localized: "This device has no Bluetooth to share.")

    /// The line under Bluetooth: what it shares while it can be used, and why
    /// it cannot be used otherwise.
    static func detail(for access: BluetoothAccess) -> String {
        switch access {
        case .notDetermined, .allowed: note
        case .denied: denied
        case .restricted: restricted
        case .unavailable: unavailable
        }
    }

    /// What VoiceOver adds to the row: only where the switch will explain
    /// instead of turning on.
    static func hint(for access: BluetoothAccess) -> String {
        switch access {
        case .denied:
            String(localized: "Andarium is not allowed to use Bluetooth. Turning this on offers to open Settings.")
        case .restricted:
            String(localized: "Bluetooth is restricted on this device. Turning this on explains why.")
        case .unavailable, .notDetermined, .allowed:
            ""
        }
    }

    /// An alert about Bluetooth: its title and message, and whether Settings
    /// has the way out.
    struct Alert: Equatable {
        var title: String
        var message: String
        var offersSettings: Bool
    }

    /// The alert for turning Bluetooth on while iOS refuses it; nil for any
    /// other access.
    static func alert(for access: BluetoothAccess) -> Alert? {
        switch access {
        case .denied:
            Alert(
                title: String(localized: "Allow Bluetooth access"),
                message: String(
                    localized:
                        "iOS is not allowing Andarium to use Bluetooth. Turn on Bluetooth for Andarium in Settings, then come back to use it."
                ),
                offersSettings: true)
        case .restricted:
            Alert(
                title: String(localized: "Bluetooth is restricted"),
                message: String(
                    localized:
                        "This device\u{2019}s settings, such as Screen Time or a profile, do not let apps use Bluetooth, so Andarium cannot share it."
                ),
                offersSettings: false)
        case .unavailable, .notDetermined, .allowed:
            nil
        }
    }
}
