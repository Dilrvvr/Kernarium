// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// The same code the screens run, for the key of this boot, once Android
/// has booted and adbd answers (up to 15 minutes).
///
/// The key is the guest's own: the application makes it as the start
/// begins, and Erase guest, which an automation launch (`ANDARIUM_ERASE`)
/// runs first, deletes the one before it. A test that made a key of its
/// own, or read the old one, would hold a key the guest was not given and
/// be refused for as long as it kept it. So the key is read again on every
/// attempt and never made here; the one adbd accepts is the one returned.
func readyOperations() async throws -> AdbGuestOperations {
    let store = AppEntry.fromArguments().adbKeyStore
    let deadline = ContinuousClock.now + .seconds(15 * 60)
    var lastError = "none"
    var lastReport = ContinuousClock.now
    while ContinuousClock.now < deadline {
        do {
            if let identity = try store.existingIdentity() {
                let operations = AdbGuestOperations(identity: identity, clock: GuestRunClock(), device: "device", run: GuestRunMark.random())
                let booted = try await operations.shell("getprop sys.boot_completed")
                if booted.text.hasPrefix("1") { return operations }
                lastError = "boot_completed reads \(booted.text.debugDescription)"
            } else {
                lastError = "the application has not made the guest's key yet"
            }
        } catch {
            lastError = String(describing: error)
        }
        if ContinuousClock.now - lastReport > .seconds(30) {
            print("ADBVSOCK: waiting for Android: \(lastError)")
            lastReport = ContinuousClock.now
        }
        try await Task.sleep(for: .seconds(5))
    }
    Issue.record("Android did not finish booting in 15 minutes; last: \(lastError)")
    throw CancellationError()
}
