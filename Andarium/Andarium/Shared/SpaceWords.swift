// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The words of a start the device has too little space for, in the person's
/// language. `StartSpace` (GuestHostCore) says them in English for Kernarium,
/// which is not localized; the figures come from it.
enum StartSpaceWords {
    static let title = String(localized: "Not enough free space")

    static func message(neededBytes: UInt64, freeBytes: UInt64, device: String) -> String {
        String(
            localized: "Starting needs \(Formats.size(bytes: neededBytes)) free. This \(device) has \(Formats.size(bytes: freeBytes)).")
    }
}

/// What Home says when Resize is asked at the largest size storage can have.
enum StorageSizeWords {
    /// The alert's title; the figure is the last size Resize offers.
    static func largest(gib: Int) -> String {
        String(localized: "\(Formats.size(gib: gib)) is the largest size")
    }
}

/// What the screen over a guest paused for want of space says, as
/// `SpacePause` says it in English: the figures and the stage are its, the
/// sentences are one string each so a language can order them as it needs. A
/// test asks for a language by `locale`.
enum SpacePauseWords {
    static func title(_ pause: SpacePause, locale: Locale = .current) -> String {
        let guest = pause.guest
        switch pause.stage {
        case .pausing: return String(localized: LocalizedStringResource("Pausing \(guest)", locale: locale))
        case .paused: return String(localized: LocalizedStringResource("\(guest) is paused", locale: locale))
        case .notPaused: return String(localized: LocalizedStringResource("\(guest) is still running", locale: locale))
        }
    }

    static func detail(_ pause: SpacePause, locale: Locale = .current) -> String {
        // Shut down that only stops the run is Kernarium's.
        guard pause.ending == .powerOff else { return pause.detail }
        let guest = pause.guest
        let needed = Formats.size(bytes: RunSpace.resumeAtBytes)
        let free = Formats.size(bytes: pause.freeBytes)
        if pause.working == .shuttingDown {
            return String(localized: LocalizedStringResource("\(guest) is saving what it has and shutting down.", locale: locale))
        }
        switch pause.stage {
        case .pausing:
            return String(localized: LocalizedStringResource("This device has \(free) of free space left. \(guest) is saving what it has to storage.", locale: locale))
        case .paused:
            if pause.stillShort {
                return String(localized: LocalizedStringResource("Only \(free) is free. Free up more space, then resume. \(guest) needs \(needed) free to continue.", locale: locale))
            }
            return String(localized: LocalizedStringResource("\(free) is free. Free up space, then resume: \(guest) needs \(needed) free.", locale: locale))
        case .notPaused:
            if pause.stillShort {
                return String(localized: LocalizedStringResource("Only \(free) is free. Shut \(guest) down before space runs out, or free up more and check again: it needs \(needed).", locale: locale))
            }
            return String(localized: LocalizedStringResource("Only \(free) is free. Shut \(guest) down before space runs out, or free up space and check again.", locale: locale))
        }
    }

    static let resuming = String(localized: "Resuming\u{2026}")
    static let shuttingDown = String(localized: "Shutting down\u{2026}")
    static let pausing = String(localized: "Pausing\u{2026}")
}
