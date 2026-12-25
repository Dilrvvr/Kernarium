// SPDX-License-Identifier: GPL-2.0-or-later

#if FEEDBACK_MAIL

import Foundation

/// What Send feedback reads from a live run.
extension LiveRuntime {
    /// The PNG of the picture the guest's display view presents now, made by
    /// the runtime from the view's own frame: not the screens over it and not
    /// a sheet, at the pixels the runtime draws (the view's drawable), with the
    /// encoding of its codes in the file. nil when no guest runs, the view is
    /// not on screen, or the runtime could not make the picture.
    func captureGuestDisplay() async -> Data? {
        await GuestFrameCapture.presented()
    }

    func runningSeconds() -> Int? {
        runStartedAt.map { max(0, Int(Date().timeIntervalSince($0))) }
    }
}

/// One capture through the runtime's entry (`kernarium_runtime_loader_capture_guest_frame`).
nonisolated enum GuestFrameCapture {
    /// What the runtime's callback resumes: the entry gives its callback one pointer of context.
    private final class Pending {
        let continuation: CheckedContinuation<Data?, Never>
        init(_ continuation: CheckedContinuation<Data?, Never>) { self.continuation = continuation }
    }

    /// The picture the display view presents now, as the PNG file the runtime wrote.
    static func presented() async -> Data? {
        await picture(geometry: UInt32(KERNARIUM_RUNTIME_CAPTURE_PRESENTED))
    }

    /// The runtime's entry, which a test replaces.
    typealias Start = (UInt32, kernarium_runtime_capture_callback?, UnsafeMutableRawPointer?) -> Int32

    /// The picture of `geometry` (`KERNARIUM_RUNTIME_CAPTURE_*`). The runtime calls back exactly once, on a thread
    /// of its own, and ends a capture it cannot finish itself, so this does not wait for ever. The callback may
    /// run before the entry has returned here, so its context is ready before the entry is called.
    static func picture(
        geometry: UInt32, start: Start = kernarium_runtime_loader_capture_guest_frame
    ) async -> Data? {
        await withCheckedContinuation { continuation in
            let pending = Unmanaged.passRetained(Pending(continuation))
            let started = start(
                geometry,
                { context, capture in
                    // A C function pointer captures nothing, so the file's reader is named in full.
                    let pending = Unmanaged<Pending>.fromOpaque(context!).takeRetainedValue()
                    pending.continuation.resume(returning: GuestFrameCapture.file(of: capture))
                },
                pending.toOpaque())
            if started != 0 {
                // No runtime is loaded, or the entry refused: nothing runs and the callback never will.
                pending.release()
                continuation.resume(returning: nil)
            }
        }
    }

    /// The file of a capture that was made; its bytes are the runtime's only until the callback returns.
    static func file(of capture: UnsafePointer<kernarium_runtime_capture>?) -> Data? {
        guard let capture = capture?.pointee, capture.status == UInt32(KERNARIUM_RUNTIME_CAPTURE_OK),
              let png = capture.png, capture.png_size > 0 else { return nil }
        return Data(bytes: png, count: capture.png_size)
    }
}

#endif
