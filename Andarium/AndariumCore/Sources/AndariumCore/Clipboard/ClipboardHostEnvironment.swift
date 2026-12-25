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

/// What an automatic read found (`startAutomaticRead`).
public struct ClipboardRead: Equatable, Sendable {
    /// The pasteboard's change count after the read, or the other count found where it was to be read.
    public var count: Int
    /// Whether the pasteboard holds text.
    public var hasStrings: Bool
    /// The text, or nil when iOS gave none or the pasteboard had another count.
    public var body: ClipboardFrame.Body?
    /// Milliseconds iOS took to answer for the content, timed where the read is made.
    public var took: Int64

    public init(count: Int, hasStrings: Bool, body: ClipboardFrame.Body?, took: Int64 = 0) {
        self.count = count
        self.hasStrings = hasStrings
        self.body = body
        self.took = took
    }
}

/// A write or a clear of the pasteboard that was made (`writePasteboard`, `clearPasteboard`): the change count just
/// before it and just after it.
public struct ClipboardChange: Equatable, Sendable {
    public var before: Int
    public var after: Int

    public init(before: Int, after: Int) {
        self.before = before
        self.after = after
    }
}

/// What the Cmd-V chord's read found (`readChord`).
public struct ClipboardChordRead: Equatable, Sendable {
    public var body: ClipboardFrame.Body?
    /// The change count, or nil where another copy came during the read.
    public var count: Int?

    public init(body: ClipboardFrame.Body?, count: Int?) {
        self.body = body
        self.count = count
    }
}

/// What the host table (`ClipboardHost`) does to the world. Every call is on
/// the main thread, and none waits for the system's pasteboard service, which
/// can be silent for any length of time: the application knows the count it saw
/// last (`pasteboardCount`), and asks for reads, writes and clears on a worker
/// of its own, in the order of the calls, to answer later on the main thread,
/// never from inside the call. The content is read by `readChord`, for the
/// Cmd-V chord (K5) alone, and by `startAutomaticRead`. Nothing here writes to
/// the pasteboard while the app is away: the table calls `writePasteboard` only
/// in phase Live, and the application drops what it has not begun when it
/// leaves.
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
    /// The change count the application saw last while in front, or nil where none has answered since it came back.
    var pasteboardCount: Int? { get }
    /// The plain text and HTML of the pasteboard, for the Cmd-V chord: a content read.
    func readChord(done: @escaping @MainActor (ClipboardChordRead) -> Void)
    /// Writes one item and nothing else, if the pasteboard then has the count `expecting` or holds no items; a nil
    /// `expecting` writes over whatever it holds. `done` gets nil where nothing was written.
    func writePasteboard(
        _ body: ClipboardFrame.Body, options: ClipboardWriteOptions, expecting: Int?,
        done: @escaping @MainActor (ClipboardChange?) -> Void)
    /// Sets the pasteboard's items to none, if it has the count `expecting`. `done` gets nil where it did not.
    func clearPasteboard(expecting: Int, done: @escaping @MainActor (ClipboardChange?) -> Void)

    // Copies that go by themselves.
    /// Reads the pasteboard's text off the main thread, if it still has `count`, for `automaticReadFinished`. iOS may
    /// ask the person first: the read waits for their answer, however long that takes.
    func startAutomaticRead(_ number: Int, count: Int)
    /// This run reads no more copies by itself (`ClipboardHost.ReadStop`).
    func automaticReadsStopped(_ why: ClipboardHost.ReadStop)
    /// iOS asked the person about a read; `refused` where the person let nothing through. The application keeps that
    /// iOS ever did.
    func automaticReadAsked(refused: Bool)
    /// Whether iOS has ever asked about a read on this device. Before it has, it has no setting to deny with, so an
    /// empty quick answer says nothing of it.
    var iOSHasAsked: Bool { get }
    /// A read gave a copy made elsewhere without iOS asking the person: iOS allows the reads.
    func automaticReadAllowed()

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
