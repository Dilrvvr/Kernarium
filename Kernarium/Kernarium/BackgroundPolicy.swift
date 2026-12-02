// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a guest does when Kernarium leaves the foreground. A guest runs only
/// in the foreground unless its owner chose otherwise: the background modes
/// keep the guest's CPUs busy on the battery, so each is opt-in per guest.
enum BackgroundMode: String, CaseIterable, Identifiable {
    /// Write the guest's storage back and pause it, as every app does.
    case off
    /// Keep the guest running while its display shows in a Picture in Picture
    /// window, which iOS keeps alive for as long as the user leaves it open.
    case pictureInPicture

    var id: String { rawValue }

    var title: String {
        switch self {
        case .off: "Pause the guest"
        case .pictureInPicture: "Keep running in Picture in Picture"
        }
    }

    var explanation: String {
        switch self {
        case .off:
            "The guest pauses while you are away."
        case .pictureInPicture:
            "The guest keeps running in a small window. Close it to " +
                "pause the guest."
        }
    }
}

/// The mode each guest chose, stored under the guest's name. A guest that
/// never chose one pauses.
struct BackgroundSettings {
    static let keyPrefix = "background.mode."
    /// Automation's way to run one launch in a mode without changing what the
    /// user chose, as the other `KERNARIUM_` knobs do.
    static let environmentKey = "KERNARIUM_BACKGROUND_MODE"
    /// "0" keeps the vCPUs at full priority while the guest is kept running,
    /// so a measurement can compare the two.
    static let throttleEnvironmentKey = "KERNARIUM_BACKGROUND_THROTTLE"

    private let defaults: UserDefaults
    private let environment: [String: String]

    init(
        defaults: UserDefaults = .standard,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) {
        self.defaults = defaults
        self.environment = environment
    }

    func mode(forGuest guest: String) -> BackgroundMode {
        if let forced = environment[Self.environmentKey]
            .flatMap(BackgroundMode.init(rawValue:)) {
            return forced
        }
        return defaults.string(forKey: Self.keyPrefix + guest)
            .flatMap(BackgroundMode.init(rawValue:)) ?? .off
    }

    /// Whether a guest kept running in the background runs at the system's
    /// background priority. It does unless automation says otherwise.
    var throttlesKeptGuest: Bool {
        environment[Self.throttleEnvironmentKey] != "0"
    }

    func setMode(_ mode: BackgroundMode, forGuest guest: String) {
        if mode == .off {
            defaults.removeObject(forKey: Self.keyPrefix + guest)
        } else {
            defaults.set(mode.rawValue, forKey: Self.keyPrefix + guest)
        }
    }
}

/// A scheduled action that can be withdrawn.
@MainActor
protocol BackgroundCancellable: AnyObject {
    func cancel()
}

/// Everything the background policy does to the guest, the display and the
/// system, behind one seam so the policy can be tested without any of them.
@MainActor
protocol BackgroundEffects: AnyObject {
    /// The hold on the guest's GPU requests, which keeps every one off the
    /// host GPU while iOS has revoked it. It can be taken from any thread.
    var gpuHold: GuestGPUHold { get }
    /// Writes the guest's storage back and leaves it running. Waits for the
    /// write-back until `deadline`, or not at all when it is nil.
    func flushGuest(until deadline: DispatchTime?)
    /// Writes the guest's storage back and suspends it.
    func quiesceGuest(reason: String, until deadline: DispatchTime?)
    func resumeGuest()
    /// Asks the guest to trim its page cache while it runs unseen.
    func setPageCacheTrimming(_ enabled: Bool)
    /// Runs the guest's vCPUs at the system's background priority while it
    /// runs unseen, so it keeps going on a fraction of the power.
    func setBackgroundThrottle(_ enabled: Bool)

    /// Whether iOS will start the Picture in Picture window as the app leaves.
    var pictureInPictureCanStart: Bool { get }
    var pictureInPictureActive: Bool { get }
    func stopPictureInPicture()

    /// Keeps the process scheduled while the policy waits on the system;
    /// the returned value ends the wait.
    func keepScheduled(named name: String) -> BackgroundCancellable
    func schedule(
        after seconds: TimeInterval,
        _ action: @escaping @MainActor () -> Void
    ) -> BackgroundCancellable
}

/// Decides what happens to the guest at each lifecycle edge. It owns no
/// system facility: it asks its effects, in an order that keeps the GPU safe.
///
/// iOS revokes the host GPU a few seconds after the app enters the
/// background unless something keeps it running, and a guest request that
/// reaches the GPU then makes the guest's Vulkan device lost for good. So the
/// GPU is held at the edge and released only once the guest is safe: quiesced
/// (it issues nothing), or kept alive by a Picture in Picture window that
/// iOS has started.
@MainActor
final class BackgroundController: PictureInPictureEvents {
    enum Phase: Equatable {
        case foreground
        /// In the background with the GPU held, waiting for the Picture in
        /// Picture window the system starts on its own.
        case awaitingPictureInPicture
        /// In the background, the guest running behind its window.
        case keptRunning
        /// In the background with the guest paused.
        case quiesced
    }

    /// How long iOS gets to show the window before the guest is paused: it
    /// starts it about a second and a half after the app leaves.
    static let pictureInPictureStartBudget: TimeInterval = 3
    /// What the edge handler's own work may take: the watchdog answers to the
    /// handler as a whole.
    static let edgeBudget = DispatchTimeInterval.seconds(4)
    private(set) var phase = Phase.foreground {
        didSet {
            guard phase != oldValue else { return }
            print("Kernarium: background policy \(oldValue) -> \(phase)")
        }
    }
    private let effects: any BackgroundEffects
    private let mode: () -> BackgroundMode
    private var startDeadline: (any BackgroundCancellable)?
    private var keepScheduled: (any BackgroundCancellable)?
    private var guestQuiesced = false
    /// The guest is paused for want of space on the device
    /// (`GuestSpacePause`), which only the person ends. While it is, no edge
    /// resumes the guest, writes its storage back or quiesces it: any of them
    /// would end the suspension, and a quiesce would write the RAM image the
    /// device has no room for.
    private(set) var spaceHeld = false

    init(
        effects: any BackgroundEffects,
        mode: @escaping () -> BackgroundMode
    ) {
        self.effects = effects
        self.mode = mode
    }

    func didEnterBackground() {
        guard phase == .foreground else { return }
        let deadline = DispatchTime.now() + Self.edgeBudget
        let chosen = mode()
        // The edge the hold's timing is measured from.
        print("Kernarium: background edge, mode \(chosen.rawValue)")
        // A guest paused for space stays as it is, and resident: the GPU is
        // held as for any guest that leaves the foreground, and nothing else
        // is asked of it.
        if spaceHeld {
            holdGPU(before: deadline)
            phase = .quiesced
            return
        }
        holdGPU(before: deadline)
        switch chosen {
        case .pictureInPicture
        where effects.pictureInPictureActive ||
            effects.pictureInPictureCanStart:
            effects.flushGuest(until: deadline)
            if effects.pictureInPictureActive {
                keepGuestRunning()
            } else {
                awaitPictureInPicture()
            }
        case .off, .pictureInPicture:
            quiesce(reason: "background", until: deadline)
        }
    }

    /// Whether the guest is running as far as the policy can say: it has not
    /// paused it for the background, and the space pause has not stopped it.
    var guestRuns: Bool { phase != .quiesced && !spaceHeld }

    /// Whether the application is in the foreground.
    var isForeground: Bool { phase == .foreground }

    /// The guest is being paused for space. A guest the policy keeps running
    /// out of sight stops being kept: whatever runs it unseen ends first, so
    /// the suspension is not throttled, and the policy stands as for a guest
    /// it paused, without a quiesce of its own.
    func spacePauseBegan() {
        guard !spaceHeld else { return }
        spaceHeld = true
        switch phase {
        case .keptRunning:
            endKeptRunning()
            holdGPU()
            effects.stopPictureInPicture()
            phase = .quiesced
        case .awaitingPictureInPicture:
            endWait()
            phase = .quiesced
        case .foreground, .quiesced:
            break
        }
    }

    /// The pause for space ended: the person resumed the guest, or it could
    /// not be paused and runs on. A guest that runs on, behind an application
    /// that has left the foreground, is paused as the background asks, which
    /// is what the edge would have done.
    func spacePauseEnded(guestSuspended: Bool) {
        guard spaceHeld else { return }
        spaceHeld = false
        if !guestSuspended && phase == .quiesced && !guestQuiesced {
            quiesce(reason: "background")
        }
    }

    /// The Picture in Picture window is on screen. A window iOS shows after the
    /// policy gave up waiting for it (the guest is quiesced) is not taken, and
    /// the window closes.
    @discardableResult
    func pictureInPictureDidStart() -> Bool {
        guard phase == .awaitingPictureInPicture else { return phase != .quiesced }
        endWait()
        keepGuestRunning()
        return true
    }

    /// iOS would not show the window.
    func pictureInPictureDidFailToStart() {
        guard phase == .awaitingPictureInPicture else { return }
        endWait()
        quiesce(reason: "picture in picture did not start")
    }

    /// The user closed the window. In the foreground that is the app's own
    /// doing and changes nothing; in the background nothing keeps the process
    /// running any more.
    func pictureInPictureDidStop() {
        switch phase {
        case .awaitingPictureInPicture:
            pictureInPictureDidFailToStart()
        case .keptRunning:
            endKeptRunning()
            holdGPU()
            quiesce(reason: "picture in picture closed")
        case .foreground, .quiesced:
            break
        }
    }

    /// The app is on screen again: the window has done its work.
    func didBecomeActive() {
        if effects.pictureInPictureActive {
            effects.stopPictureInPicture()
        }
    }

    /// The guest restarted itself and its new kernel's console answers. What
    /// the policy applied to the guest belongs to a kernel, and the new one
    /// boots with neither the page-cache trimming nor the throttled vCPUs, so
    /// a guest kept running in the background gets both again. A guest in the
    /// foreground or paused wants neither; a guest that paused or is waiting
    /// for the window cannot have restarted into a running boot, since the
    /// runtime holds the next boot back while the GPU is held.
    func guestDidRestart() {
        switch phase {
        case .keptRunning:
            effects.setPageCacheTrimming(true)
            effects.setBackgroundThrottle(true)
        case .foreground, .awaitingPictureInPicture, .quiesced:
            break
        }
    }

    func willEnterForeground() {
        endWait()
        if phase == .keptRunning {
            endKeptRunning()
        }
        effects.gpuHold.release()
        if guestQuiesced {
            effects.resumeGuest()
            guestQuiesced = false
        }
        phase = .foreground
    }

    /// Holds the GPU, and the camera wait that may come first stays inside
    /// `deadline`, the edge's, when there is one.
    private func holdGPU(before deadline: DispatchTime? = nil) {
        effects.gpuHold.hold(before: deadline)
    }

    private func awaitPictureInPicture() {
        phase = .awaitingPictureInPicture
        keepScheduled = effects.keepScheduled(named: "picture-in-picture")
        startDeadline = effects.schedule(
            after: Self.pictureInPictureStartBudget
        ) { [weak self] in
            self?.pictureInPictureDidFailToStart()
        }
    }

    /// The window is up, so the host GPU stays available: the guest may use
    /// it again.
    private func keepGuestRunning() {
        effects.gpuHold.release()
        effects.setPageCacheTrimming(true)
        effects.setBackgroundThrottle(true)
        phase = .keptRunning
    }

    /// The guest is no longer to run unseen: it returns to full speed before
    /// anything else is asked of it, so a quiesce is not throttled.
    private func endKeptRunning() {
        effects.setBackgroundThrottle(false)
        effects.setPageCacheTrimming(false)
    }

    /// Quiesces with the whole of the edge budget, from now.
    private func quiesce(reason: String) {
        quiesce(reason: reason, until: DispatchTime.now() + Self.edgeBudget)
    }

    private func quiesce(reason: String, until deadline: DispatchTime) {
        effects.quiesceGuest(reason: reason, until: deadline)
        guestQuiesced = true
        phase = .quiesced
    }

    private func endWait() {
        startDeadline?.cancel()
        startDeadline = nil
        keepScheduled?.cancel()
        keepScheduled = nil
    }
}
