// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The guest's GPU request gate as the background policy drives it. The runtime
/// serializes the two calls, which may be made from any thread.
nonisolated protocol GuestGPUGate: Sendable {
    /// Closes the gate: no guest request reaches the host GPU afterwards. On
    /// an Android guest it first ends the guest's running camera video and
    /// waits (two seconds at most) until the guest has stopped it, so a
    /// recording that runs ends before the guest's GPU requests stop.
    func hold()
    /// `hold()` for a caller whose deadline leaves `left` seconds: the camera
    /// wait takes what is left of them after the second the gate itself may
    /// wait for a request that is running, and never more than it does in
    /// `hold()`. The deadline limits the camera's wait and not that second,
    /// which the gate always has.
    func hold(within left: TimeInterval)
    func release()
}

nonisolated extension GuestGPUGate {
    func hold(within left: TimeInterval) { hold() }
}

/// The hold on the guest's GPU requests.
///
/// iOS revokes the host GPU a few seconds after the app enters the background,
/// and a guest request that reaches the GPU then is rejected: the Vulkan device
/// survives only the rejections the driver can see. The hold may wait for the
/// guest's camera, so the calls are serialized: a release never runs between a
/// hold's start and its landing.
nonisolated final class GuestGPUHold: @unchecked Sendable {
    private let gate: any GuestGPUGate
    /// The state below. Never held across the gate's `hold()`, which may wait
    /// for the guest's camera.
    private let lock = NSLock()
    /// Serializes `hold()` and `release()`, which may wait on the gate.
    private let serial = NSLock()
    /// A hold is taken or being taken.
    private var held = false

    init(gate: any GuestGPUGate) {
        self.gate = gate
    }

    var isHeld: Bool { lock.withLock { held } }

    /// Holds the GPU now. Returns whether this call took the hold, which is
    /// not so when it was taken.
    ///
    /// The gate may wait for requests already inside the device, and for the
    /// guest's camera, so a caller that arrives while another is holding waits
    /// for it. `deadline` is the one the caller must be back inside (the
    /// edge's): the camera's wait is limited to what it leaves when the gate is
    /// asked, after any wait for another hold.
    @discardableResult
    func hold(before deadline: DispatchTime? = nil) -> Bool {
        serial.lock()
        defer { serial.unlock() }
        lock.lock()
        guard !held else {
            lock.unlock()
            return false
        }
        held = true
        lock.unlock()
        if let deadline {
            let left =
                Double(
                    Int64(clamping: deadline.uptimeNanoseconds) - Int64(clamping: DispatchTime.now().uptimeNanoseconds)
                ) / 1_000_000_000
            gate.hold(within: left)
        } else {
            gate.hold()
        }
        return true
    }

    /// Releases the hold if it is taken. Returns whether it released one.
    @discardableResult
    func release() -> Bool {
        serial.lock()
        defer { serial.unlock() }
        lock.lock()
        defer { lock.unlock() }
        guard held else { return false }
        gate.release()
        held = false
        return true
    }
}
