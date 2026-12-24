// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Sends the volume keys of a slide on the Volume key (`KeyBarSlide` counts them) at a pace Android takes, so
/// that Android ends at the level the slide counted to.
///
/// While something plays, Android takes every volume key, and a slide's steps go as they are counted
/// (`somethingPlays`). While nothing does, it drops a volume key that comes with its volume panel hidden (the key
/// only shows the panel) and every key of the long press timeout that follows: 500 ms, or what a person set as
/// Android's touch and hold delay (`VolumeController.suppressAdjustment` in AOSP's `AudioService`). A slide
/// cannot see whether the panel is up, so it then shows it with two keys, one each way, which Android drops both
/// or takes both, and sends the counted steps once that time is over. While the same touch goes on and the panel
/// is still up, further steps go at once. Owed keys go one by one, `spacing` apart: the guest's input buffer holds
/// only 16 presses, and a long slide counts more.
///
/// Both keys stand for nothing only away from the ends of the scale: at the end a slide goes toward, the first
/// is without effect and the second counts, which the steps that follow make good. A slide that goes back to
/// where it began before they are sent leaves Android one step inside that end. An app that takes the volume
/// keys itself gets both, as the host cannot tell that Android's panel is down.
@MainActor
public final class KeyBarSlidePacer {
    /// Presses the key device's volume key, up or down.
    public typealias Press = @MainActor @Sendable (_ up: Bool) -> Void

    /// Android's long press timeout where nobody has set one.
    public static let longPress = Duration.milliseconds(500)
    /// The longest timeout the slide waits out; Android's own settings offer up to 1.5 seconds.
    public static let longestPress = Duration.seconds(3)
    /// Beyond the timeout: the keys take time to reach Android, and its panel to come up.
    public static let margin = Duration.milliseconds(150)
    /// How long after its last key the panel is taken to be up still (Android hides it after 3 seconds).
    public static let panelStays = Duration.seconds(2)
    /// How much later than due owed steps may be sent, after the wait for Android and between one key and the next.
    /// Past it (the application was suspended) they are dropped: a volume that changes much after the slide would
    /// surprise more than one that did not move.
    public static let lateness = Duration.seconds(1)
    /// Between one owed key and the next.
    public static let spacing = Duration.milliseconds(10)
    /// How long ago a sound may have been for Android to take it as still playing: its own rule looks back that far.
    public static let heardWindow = Duration.milliseconds(500)
    /// How long the read of Android's timeout may take.
    public static let readLimit = Duration.seconds(3)

    /// Android's touch and hold delay, which its audio service takes as the timeout above.
    public static let timeoutCommand = "settings get secure long_press_timeout"

    /// Reads the setting's answer: milliseconds, or `null` where it is unset. Nil for anything else.
    public static func timeout(from text: String) -> Duration? {
        let answer = text.trimmingCharacters(in: .whitespacesAndNewlines)
        if answer == "null" { return longPress }
        guard let milliseconds = Int(answer), milliseconds >= 0 else { return nil }
        return min(.milliseconds(milliseconds), longestPress)
    }

    /// Whether something plays, as Android's rule asks, as far as the host can tell: the guest gave its sound
    /// output something audible within `heardWindow` (`heard`), or its output runs (`outputRuns`) and a media
    /// session says it plays, as a player at volume 0 is not heard. The output runs on for about 3 s after its
    /// last sound, so that alone says nothing.
    public static func somethingPlays(outputRuns: Bool, heard: Bool, sessionPlays: Bool) -> Bool {
        heard || (outputRuns && sessionPlays)
    }

    private let sleep: KeyBarVolume.Sleep
    private let now: @MainActor () -> ContinuousClock.Instant
    private(set) var timeout = KeyBarSlidePacer.longPress
    private var press: Press?
    /// The touch whose keys last showed the panel.
    private var touch: CGPoint?
    private var lastKey: ContinuousClock.Instant?
    /// The task that sends the owed steps (positive louder), and since when it waits for Android to take keys.
    private(set) var waiting: Task<Void, Never>?
    private var waitingSince: ContinuousClock.Instant?
    private var owed = 0

    public init(
        sleep: @escaping KeyBarVolume.Sleep = { try await Task.sleep(for: $0) },
        now: @escaping @MainActor () -> ContinuousClock.Instant = { .now }
    ) {
        self.sleep = sleep
        self.now = now
    }

    /// `steps` (positive louder) that the touch which began at `start` has just counted, sent through `press`:
    /// at once while something `plays` (`somethingPlays`), else paced. `shell` is asked for Android's timeout as
    /// the panel is shown; without one the default stands.
    public func take(
        _ steps: Int, from start: CGPoint, plays: Bool, shell: (any GuestShell)?, press: @escaping Press
    ) {
        guard steps != 0 else { return }
        self.press = press
        if plays {
            sendAtOnce(steps, from: start)
        } else if waiting != nil, !isLate {
            owed += steps
            touch = start
        } else if waiting == nil, touch == start, let lastKey, now() - lastKey < Self.panelStays {
            owed = steps
            sendOwed()
        } else {
            showPanel(for: start, steps: steps, shell: shell)
        }
    }

    /// The key is gone from the screen: nothing more is sent.
    public func cancel() {
        waiting?.cancel()
        waiting = nil
        waitingSince = nil
        owed = 0
        touch = nil
        lastKey = nil
        press = nil
    }

    /// Whether what is owed has become too old to send: the wait for Android to take keys, or else the gap after the
    /// last key, ran `lateness` past its due time.
    private var isLate: Bool {
        guard let since = waitingSince ?? lastKey else { return false }
        let due = waitingSince == nil ? Self.spacing : timeout + Self.margin
        return now() - since > due + Self.lateness
    }

    /// While something plays Android drops no key: nothing is waited for, and the panel needs no keys of its own.
    /// Steps that still waited go with these.
    private func sendAtOnce(_ steps: Int, from start: CGPoint) {
        touch = start
        if waiting == nil {
            for _ in 0..<abs(steps) { key(up: steps > 0) }
        } else if waitingSince == nil, !isLate {
            // Owed keys are going one by one: these follow them.
            owed += steps
        } else {
            // What waited for Android goes now, with these; what is too old stays behind.
            owed = (isLate ? 0 : owed) + steps
            waiting?.cancel()
            waiting = nil
            waitingSince = nil
            sendOwed()
        }
    }

    private func showPanel(for start: CGPoint, steps: Int, shell: (any GuestShell)?) {
        waiting?.cancel()
        touch = start
        owed = steps
        key(up: steps > 0)
        key(up: steps < 0)
        waitingSince = now()
        readTimeout(shell)
        waiting = Task { [weak self] in await self?.sendOnceAndroidTakesKeys() }
    }

    private func readTimeout(_ shell: (any GuestShell)?) {
        guard let shell else { return }
        Task { [weak self] in
            let output = try? await shell.run(Self.timeoutCommand, limit: Self.readLimit)
            guard let read = output.flatMap({ Self.timeout(from: $0.text) }) else { return }
            self?.timeout = read
        }
    }

    private func sendOnceAndroidTakesKeys() async {
        var waited = Duration.zero
        // The timeout read meanwhile may be longer than the one the wait began with.
        while waited < timeout + Self.margin {
            let rest = timeout + Self.margin - waited
            do { try await sleep(rest) } catch { return }
            guard !Task.isCancelled else { return }
            waited += rest
        }
        if isLate { owed = 0 }
        waitingSince = nil
        sendNext()
        await sendRest()
    }

    /// The first owed key at once, the others after it.
    private func sendOwed() {
        sendNext()
        if owed != 0 { waiting = Task { [weak self] in await self?.sendRest() } }
    }

    private func sendRest() async {
        while owed != 0 {
            do { try await sleep(Self.spacing) } catch { return }
            guard !Task.isCancelled else { return }
            if isLate { owed = 0 }
            sendNext()
        }
        waiting = nil
    }

    /// One owed key, if any is.
    private func sendNext() {
        guard owed != 0 else { return }
        let up = owed > 0
        owed += up ? -1 : 1
        key(up: up)
    }

    private func key(up: Bool) {
        press?(up)
        lastKey = now()
    }
}
