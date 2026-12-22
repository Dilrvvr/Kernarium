// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// HID keyboard-page usages the clipboard's key rows name.
public enum ClipboardKeys {
    public static let leftControl: UInt32 = 0xE0
    public static let leftCommand: UInt32 = 0xE3
    public static let rightCommand: UInt32 = 0xE7
    public static let v: UInt32 = 0x19

    /// Command is Meta to Android: the two keys the host holds back.
    public static func isCommand(_ usage: UInt32) -> Bool { usage == leftCommand || usage == rightCommand }

    /// A modifier other than Command (Control, Shift, Option, in both places).
    public static func isOtherModifier(_ usage: UInt32) -> Bool {
        (0xE0...0xE7).contains(usage) && !isCommand(usage)
    }
}

/// The options of one pasteboard write.
public struct ClipboardWriteOptions: Equatable, Sendable {
    /// The item stays on this device (`UIPasteboard.OptionsKey.localOnly`).
    public var localOnly: Bool
    /// The item expires this many milliseconds after the write.
    public var expiresAfterMilliseconds: Int64?

    public init(localOnly: Bool, expiresAfterMilliseconds: Int64? = nil) {
        self.localOnly = localOnly
        self.expiresAfterMilliseconds = expiresAfterMilliseconds
    }

    /// What a sensitive clip gets: this device only, and 120 s of life.
    public static let sensitive = ClipboardWriteOptions(localOnly: true, expiresAfterMilliseconds: 120_000)
    /// Any other clip: no options, so Universal Clipboard carries it.
    public static let none = ClipboardWriteOptions(localOnly: false, expiresAfterMilliseconds: nil)
}

/// What the host table (`ClipboardHost`) does to the world. Every call is on
/// the main thread. The pasteboard's metadata (`pasteboardCount`,
/// `pasteboardHasItems`, `pasteboardHasStrings`) is read by a run that writes
/// Android's copies only: a read ends when the system's pasteboard service
/// answers and has no other bound, and what the offer needs comes from the
/// application's own look (`ClipboardHost.pasteOfferDue`).
/// `readPasteboardText` is a content read and is called only inside the Cmd-V
/// chord (K5). Nothing here writes to the pasteboard while the app is
/// away: the table calls `writePasteboard` only in phase Live.
@MainActor
public protocol ClipboardHostEnvironment: AnyObject {
    /// Milliseconds on a monotonic clock.
    var now: Int64 { get }
    /// Milliseconds on a monotonic clock that keeps counting while the device sleeps, which `now` need not do: the
    /// age of a sensitive clip is measured on it, so that a copy that outlived its two minutes asleep is not written.
    var continuousNow: Int64 { get }

    // The link (vsock 5562). The host opens it: the result comes back as
    // `linkOpened` or `linkAttemptFailed`.
    func openLink()
    func closeLink()
    func send(_ frame: ClipboardFrame)

    // The pasteboard.
    /// `UIPasteboard.general.changeCount`.
    var pasteboardCount: Int { get }
    /// `numberOfItems > 0`.
    var pasteboardHasItems: Bool { get }
    /// `hasStrings`.
    var pasteboardHasStrings: Bool { get }
    /// The plain text and HTML of the pasteboard: a content read.
    func readPasteboardText() -> ClipboardFrame.Body?
    /// Writes one item and nothing else.
    func writePasteboard(_ body: ClipboardFrame.Body, options: ClipboardWriteOptions)
    /// Sets the pasteboard's items to none.
    func clearPasteboard()

    // The guest's keys, delivered in order (`GuestHardwareSink.hardwareKey`).
    func deliverKey(usage: UInt32, pressed: Bool)

    // What the person is told. Neither has words here: K8 and C3 are slots.
    /// K8: a paste failed.
    func pasteFailed()
    /// C3: the Paste control's text is on Android's clipboard.
    func pasteConfirmed()

    /// Ends the Paste control's provider load in flight.
    func cancelLoad()

    /// A line for the debug log: row ids, kinds, ids and times, never content.
    func trace(_ line: String)
}
