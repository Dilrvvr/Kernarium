// SPDX-License-Identifier: GPL-2.0-or-later

/// Gives the platform one display update. Display callbacks run before
/// drawing, so the second callback follows the update. The deadline covers
/// a display that stops ticking while the main actor can still run.
@MainActor
public final class JitFrameWait {
    private var continuation: CheckedContinuation<Void, Never>?
    private var stopUpdates: (@MainActor () -> Void)?
    private var deadline: Task<Void, Never>?
    private var sawUpdate = false

    private init() {}

    /// Subscribes to the presenting screen and returns a way to unsubscribe.
    /// A missing screen returns nil and the same deadline releases the wait.
    public static func wait(
        startUpdates: (@escaping @MainActor () -> Void) -> (@MainActor () -> Void)?
    ) async {
        let frame = JitFrameWait()
        await withTaskCancellationHandler {
            guard !Task.isCancelled else { return }
            await withCheckedContinuation { continuation in
                let expires = ContinuousClock.now + .milliseconds(200)
                frame.continuation = continuation
                frame.deadline = Task {
                    do { try await Task.sleep(until: expires, clock: .continuous) } catch { return }
                    frame.finish()
                }
                let stop = startUpdates { frame.updated() }
                if frame.continuation == nil { stop?() } else { frame.stopUpdates = stop }
            }
        } onCancel: {
            Task { @MainActor in frame.finish() }
        }
    }

    private func updated() {
        guard continuation != nil else { return }
        if sawUpdate { finish() } else { sawUpdate = true }
    }

    private func finish() {
        guard let continuation else { return }
        self.continuation = nil
        deadline?.cancel()
        deadline = nil
        stopUpdates?()
        stopUpdates = nil
        continuation.resume()
    }
}
