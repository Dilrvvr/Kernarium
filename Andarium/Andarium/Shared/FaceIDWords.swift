// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import SwiftUI

/// Every word of Face ID in Android, in one place. `name` is "Face ID" or
/// "Touch ID", the device's own (`HostBiometry`), and `device` is "iPhone" or
/// "iPad" (`HostDevice.name`); neither is translated. Android sees a fingerprint
/// sensor, so the words say "fingerprint" for what Android asks and the
/// device's name for what answers it. None of them comes from the guest.
enum FaceIDWords {
    // MARK: Home

    static let sectionTitle: LocalizedStringKey = "Security"
    static func rowTitle(_ name: String) -> String { String(localized: "\(name) in Android") }
    static func note(_ name: String) -> String {
        String(localized: "Use \(name) to unlock Android and sign in to apps.")
    }
    /// The note while the switch is on and no fingerprint has been added with it yet.
    static let nextSteps = String(localized: "Next, in Android: set a PIN, then add a fingerprint in Settings.")

    /// The line under the switch where it cannot be turned on.
    static func needsPasscode(device: String) -> String { String(localized: "Needs a passcode on this \(device)") }
    static func notEnrolled(_ name: String, device: String) -> String {
        String(localized: "\(name) isn’t set up on this \(device)")
    }
    static let notAllowed = CapabilityWords.microphoneDenied
    static let notInThisInstall = String(localized: "Not available in this install")
    /// The line under the switch after a scan found the device's faces or fingers changed.
    static let addAgain = String(localized: "Add the fingerprint again in Android")

    /// Settings while Android runs: the switch shows its state and cannot change.
    static let stopToChange = String(localized: "Stop Android to change this.")

    // MARK: Turning it on

    static func turnOnTitle(_ name: String) -> String { String(localized: "Turn on \(name) in Android?") }
    /// The risks, said before the person agrees: what apps see, who can approve,
    /// and where the keys are.
    static func turnOnMessage(_ biometry: HostBiometry, device: String) -> String {
        switch biometry {
        case .faceID:
            String(
                localized:
                    "Apps in Android will see a strong fingerprint check, and anyone whose face this \(device) knows can pass it. Android keeps the keys in software, so root can get past the check."
            )
        case .touchID:
            String(
                localized:
                    "Apps in Android will see a strong fingerprint check, and anyone whose fingerprint this \(device) knows can pass it. Android keeps the keys in software, so root can get past the check."
            )
        }
    }
    /// The same risks as three short lines, for the sheet.
    static let riskStrong = String(localized: "Apps see a strong fingerprint check.")
    static func riskAnyone(_ biometry: HostBiometry, device: String) -> String {
        switch biometry {
        case .faceID: String(localized: "Anyone whose face this \(device) knows can approve.")
        case .touchID: String(localized: "Anyone whose fingerprint this \(device) knows can approve.")
        }
    }
    static let riskSoftware = String(localized: "Android keeps the keys in software, so root can get past the check.")
    static let turnOn = String(localized: "Turn On")
    static let notNow = String(localized: "Not now")
    /// The sheet's second page: what to do in Android.
    static let nextTitle = String(localized: "Next, in Android")
    static let stepPIN = String(localized: "Set a PIN in Android’s Settings.")
    static let stepAdd = String(localized: "Add a fingerprint there.")
    static func stepTap(_ name: String) -> String { String(localized: "When Android asks, tap Use \(name).") }
    static let done = String(localized: "Done")

    /// iOS does not let Andarium use it: the way there.
    static func allowTitle(_ name: String) -> String { String(localized: "Allow \(name) access") }
    static func allowMessage(_ name: String) -> String {
        String(localized: "Turn on \(name) for Andarium in Settings.")
    }
    static let openSettings = String(localized: "Open Settings")

    // MARK: Turning it off

    static func turnOffTitle(_ name: String) -> String { String(localized: "Turn off \(name) in Android?") }
    static let turnOffMessage = String(
        localized:
            "Apps in Android will ask for your PIN instead, and some may ask you to sign in again. Your setup stays for when you turn it back on."
    )
    static let turnOff = String(localized: "Turn Off")

    // MARK: The moment Android asks

    static let scanTitle = String(localized: "Android asks for a fingerprint")
    static let setupTitle = String(localized: "Adding a fingerprint")
    static func use(_ name: String) -> String { String(localized: "Use \(name)") }
    static func useHint(_ name: String) -> String { String(localized: "Answers Android with \(name).") }
    static let notRecognized = String(localized: "Not recognized")
    static let tryAgain = String(localized: "Try Again")
    /// What iOS's sheet says under Touch ID (Face ID's sheet says nothing).
    static let reason = String(localized: "Android asks for a fingerprint.")

    // MARK: When it fails

    static func lockedTitle(_ name: String) -> String { String(localized: "\(name) is locked") }
    static func lockedText(device: String) -> String {
        String(localized: "Unlock this \(device) with its passcode, then try again.")
    }
    static func deniedTitle(_ name: String) -> String { String(localized: "\(name) is off for Andarium") }
    static func deniedText(_ name: String) -> String { String(localized: "Allow \(name) in Settings, then try again.") }
    static func notReadyTitle(_ name: String) -> String { String(localized: "\(name) isn’t set up") }
    static func notReadyText(_ name: String, device: String) -> String {
        String(localized: "Set up \(name) on this \(device), then try again.")
    }
    static func changedTitle(_ name: String, device: String) -> String {
        String(localized: "\(name) changed on this \(device)")
    }
    static let changedText = String(
        localized: "Remove the fingerprint in Android and add it again. Some apps may ask you to sign in again.")
    static func lostTitle(_ name: String) -> String { String(localized: "\(name) can’t reach Android") }
    static let lostText = String(localized: "Restart Android to use it again. Your PIN still works.")
}
