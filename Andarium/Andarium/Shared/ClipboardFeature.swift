// SPDX-License-Identifier: GPL-2.0-or-later

/// What this version offers of the clipboard. The card that sends this device's text to Android needs none of it.
enum ClipboardFeature {
    /// Whether automatic clipboard sync is offered: the Clipboard switch on Home and what it governs. While false the
    /// switch is not shown and its stored value is not read.
    static let automaticSyncOffered = false
    /// Whether Android's copies are written to this device while automatic sync is not offered.
    static let androidCopiesWithoutSync = false

    /// Whether a run writes Android's copies to this device, decided once at its start: the guest's stored switch
    /// where automatic sync is offered, and `withoutSync` where it is not, when the switch is not read.
    static func receivesAndroidCopies(switchOn: Bool, syncOffered: Bool, withoutSync: Bool) -> Bool {
        syncOffered ? switchOn : withoutSync
    }
}
