// SPDX-License-Identifier: GPL-2.0-or-later

import Dispatch
import Foundation

/// The connection to the sensor, which `BiometricStream` is.
public protocol BiometricSensorLink: AnyObject {
    func open()
    func close()
    func send(_ frame: BiometricFrame)
    /// The guest is paused or running again.
    func setPaused(_ paused: Bool)
}

extension BiometricStream: BiometricSensorLink {}

/// The device's faces or fingers, as iOS keeps them.
@MainActor
public protocol BiometricDomainReading: AnyObject {
    func read() -> BiometricDomain
}

/// The question to iOS, which the control's tap starts: one fresh context for each, and a way to close
/// its sheet when Android no longer wants the answer.
@MainActor
public protocol BiometricDeviceAsking: AnyObject {
    func ask(reason: String) async -> BiometricDeviceResult
    func abandon()
}

/// What a person sees of the sensor: the control and the notes that go with it.
@MainActor
public protocol BiometricScreen: AnyObject {
    /// The application is in front and active and Android's screen is what it shows.
    var presentationHolds: Bool { get }
    /// Something of the application's own is over Android's picture, or Android does not run
    /// (`BiometricHostEnvironment.presentationCovered`).
    var presentationCovered: Bool { get }
    /// `BiometricHostEnvironment.placeInWords`.
    var placeInWords: String { get }
    /// Where a person sees Android's screen (`BiometricHostEnvironment.presentation`).
    var presentation: BiometricPresentation? { get }
    /// A control is up.
    var hasRequest: Bool { get }
    /// Android asks (`.enrol` is a setup, `.auth` a scan): the control shows. `shown` names this showing.
    func requestArrived(_ kind: BiometricFrame.Kind, shown: Int)
    /// Android asks again after a miss: the control stays, and a person's act now is for `shown`.
    func requestContinued(shown: Int)
    /// The control goes: Android stopped asking or the request was withdrawn.
    func requestEnded()
    /// A scan's check found other faces or fingers than the setup's.
    func facesChanged()
    /// The sensor cannot be used in this boot (its connection never came, or it ended): no scan until Android
    /// restarts. Once per boot.
    func linkLost()
}

/// The host's half of Android's fingerprint sensor in a run: the machine (`BiometricHost`), its
/// connection, the device's own check and the screen. Every event of the system reaches the machine
/// through here, one at a time on the main thread, and the machine's deadlines run from one timer that
/// exists only while one is due.
///
/// A check is the control's tap asking `check`; iOS is asked only when the machine allows, and what
/// `check` answers is the machine's. Nothing here decides whether Android is told "match".
@MainActor
public final class BiometricLinkRun {
    /// Milliseconds on a clock that never goes back and does not stop while the device sleeps.
    public nonisolated static func systemClock() -> Int64 {
        Int64(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000)
    }

    /// Lines of trace one second may hold; a sensor that churns cannot fill the log.
    static let traceLinesPerSecond = 32

    /// Starts a wait of so many milliseconds and returns what gives it up.
    public typealias TimerStart = @MainActor (Int, @escaping @MainActor () -> Void) -> @MainActor () -> Void

    /// A Dispatch timer on the main queue.
    public static func mainQueueTimer(
        _ milliseconds: Int, _ fire: @escaping @MainActor () -> Void
    ) -> @MainActor () -> Void {
        let source = DispatchSource.makeTimerSource(queue: .main)
        source.schedule(deadline: .now() + .milliseconds(milliseconds))
        source.setEventHandler { MainActor.assumeIsolated { fire() } }
        source.resume()
        return { source.cancel() }
    }

    public private(set) var host: BiometricHost!
    private let bridge: Bridge
    private let startTimer: TimerStart
    private var cancelTimer: (@MainActor () -> Void)?
    private var timerDue: Int64?
    private var waiting: [Int: CheckedContinuation<BiometricCheckEnd, Never>] = [:]
    private var stopped = false

    /// `makeLink` builds the connection, which reports its events to the handler it is given. `trace` gets
    /// event names and numbers only: never a face, a tag, a secret or a hash.
    public init(
        machine: String, screen: any BiometricScreen, generations: PairingGenerations,
        secrets: any PairingSecretStore, domain: any BiometricDomainReading, asker: any BiometricDeviceAsking,
        clock: @escaping () -> Int64 = BiometricLinkRun.systemClock,
        trace: @escaping (String) -> Void = { _ in },
        startTimer: @escaping TimerStart = BiometricLinkRun.mainQueueTimer,
        makeLink: (@escaping @Sendable (BiometricStream.Event) -> Void) -> any BiometricSensorLink
    ) {
        self.startTimer = startTimer
        bridge = Bridge(screen: screen, domain: domain, asker: asker, clock: clock, trace: trace)
        host = BiometricHost(machine: machine, secrets: secrets, generations: generations, environment: bridge)
        bridge.run = self
        // The connection reports on its own queue: its events reach the main thread in batches, bounded.
        let inbox = BiometricEventInbox { [weak self] events in
            MainActor.assumeIsolated {
                for event in events { self?.linkEvent(event) }
            }
        }
        bridge.link = makeLink { inbox.post($0) }
    }

    // MARK: The run

    /// Android is about to start (or start again).
    public func guestWillStart() { run { host.guestWillStart() } }
    /// Android is stopping, powering off or restarting: the sensor's end is not told as a loss.
    public func guestIsGoingDown() { run { host.guestIsGoingDown() } }
    /// Android completed its boot: the link opens.
    public func guestDidBoot() { run { host.guestDidBoot() } }
    /// Android booted and the record of it could not be written: no link opens for this boot.
    public func bootNotRecorded() { run { host.bootNotRecorded() } }
    /// The run ends, or the guest restarts: nothing arrives after it.
    public func guestDidStop() { run { host.guestDidStop() } }

    public func setGuestPaused(_ paused: Bool) {
        bridge.link?.setPaused(paused)
        run { host.setPaused(paused) }
    }

    /// The application, its scene or the guest's view left the front for good (the background, a covering sheet).
    public func presentationLost() { run { host.presentationLost() } }
    /// A layout or a scene event: where a person sees Android's screen may be another now.
    public func presentationMayHaveChanged() { run { host.presentationMayHaveChanged() } }

    public func willResignActive() { run { host.applicationWillResignActive() } }
    public func didBecomeActive() { run { host.applicationDidBecomeActive() } }

    /// The run is over for good: the connection and the timer go, and a check that waits ends.
    public func stop() {
        guard !stopped else { return }
        run { host.guestDidStop() }
        stopped = true
        cancelTimer?()
        cancelTimer = nil
        // The machine has ended its request, closed the link and resolved its checks; what follows is the
        // backstop for a control or a wait it lost track of: nothing is left to wait for.
        if let screen = bridge.screen, screen.hasRequest { screen.requestEnded() }
        for (_, continuation) in waiting { continuation.resume(returning: .withdrawn) }
        waiting = [:]
    }

    /// One event of the connection, which the link's handler delivers.
    public func linkEvent(_ event: BiometricStream.Event) {
        guard !stopped else { return }
        switch event {
        case .opened: run { host.linkOpened() }
        case .attemptFailed: run { host.linkAttemptFailed() }
        case .lost: run { host.linkEnded() }
        case .malformed: run { host.protocolError() }
        case .frame(let frame): run { host.received(frame) }
        }
    }

    // MARK: The person's check

    /// The person closed the control.
    public func personCancelled(shown: Int) { run { host.personCancelled(shown: shown) } }
    /// The person did something in Android (`BiometricHost.personActed`).
    public func personActed() { run { host.personActed() } }
    /// The person asked Android again on purpose (`BiometricHost.personAsksAgain`).
    public func personAsksAgain() { run { host.personAsksAgain() } }

    /// The control's tap: one check of iOS if the machine allows it, and how it ended.
    public func check(reason: String, shown: Int) async -> BiometricCheckEnd {
        switch run({ host.beginCheck(shown: shown) }) {
        case .refused(let end):
            return finished(end)
        case .proceed(let serial):
            let asker = bridge.asker
            let end = await withCheckedContinuation { (continuation: CheckedContinuation<BiometricCheckEnd, Never>) in
                waiting[serial] = continuation
                Task { @MainActor [weak self] in
                    // The request may have ended since the tap: iOS is asked only for a check that is still
                    // pending, right now.
                    guard let self, self.waiting[serial] != nil else { return }
                    let answer = await asker.ask(reason: reason)
                    self.run { self.host.finishCheck(serial: serial, result: answer) }
                }
            }
            return finished(end)
        }
    }

    private func finished(_ end: BiometricCheckEnd) -> BiometricCheckEnd {
        // The machine has told Android "unavailable"; the person is told to add the fingerprint again.
        if end == .facesChanged { bridge.screen?.facesChanged() }
        return end
    }

    // MARK: Time

    /// Runs one event of the machine, then sets the timer for the next deadline: the machine decides
    /// what is due, and this only wakes it.
    @discardableResult
    private func run<T>(_ event: () -> T) -> T {
        defer { rearm() }
        return event()
    }

    private func rearm() {
        guard !stopped else { return }
        guard let wake = host.nextWake else {
            cancelTimer?()
            cancelTimer = nil
            timerDue = nil
            return
        }
        guard wake != timerDue else { return }
        cancelTimer?()
        timerDue = wake
        let delay = max(0, wake - bridge.now)
        cancelTimer = startTimer(Int(min(delay, Int64(Int32.max)))) { [weak self] in
            guard let self else { return }
            self.timerDue = nil
            self.run { self.host.advance() }
        }
    }

    fileprivate func checkResolved(serial: Int, _ end: BiometricCheckEnd) {
        waiting.removeValue(forKey: serial)?.resume(returning: end)
    }

    // MARK: What the machine uses

    /// The machine's environment: the clock, the connection, the device's readings and the screen.
    @MainActor
    private final class Bridge: BiometricHostEnvironment {
        weak var run: BiometricLinkRun?
        var link: (any BiometricSensorLink)?
        weak var screen: (any BiometricScreen)?
        let asker: any BiometricDeviceAsking
        private let domain: any BiometricDomainReading
        private let clock: () -> Int64
        private let tracer: (String) -> Void
        private var traceLimit = BiometricTraceLimit(
            lines: BiometricLinkRun.traceLinesPerSecond, windowMilliseconds: 1_000)

        init(
            screen: any BiometricScreen, domain: any BiometricDomainReading, asker: any BiometricDeviceAsking,
            clock: @escaping () -> Int64, trace: @escaping (String) -> Void
        ) {
            self.screen = screen
            self.domain = domain
            self.asker = asker
            self.clock = clock
            self.tracer = trace
        }

        var now: Int64 { clock() }
        func openLink() { link?.open() }
        func closeLink() { link?.close() }
        func send(_ frame: BiometricFrame) { link?.send(frame) }
        var presentationHolds: Bool { screen?.presentationHolds ?? false }
        var presentationCovered: Bool { screen?.presentationCovered ?? true }
        var placeInWords: String { screen?.placeInWords ?? "no screen" }
        var presentation: BiometricPresentation? { screen?.presentation }
        func readDomain() -> BiometricDomain { domain.read() }

        func requestShown(kind: BiometricFrame.Kind, continuing: Bool, shown: Int) {
            guard let screen else { return }
            // The next try of a scan that missed keeps the card that said so.
            if continuing, screen.hasRequest {
                screen.requestContinued(shown: shown)
                return
            }
            screen.requestArrived(kind, shown: shown)
        }

        func requestEnded() { screen?.requestEnded() }
        func checkResolved(serial: Int, _ end: BiometricCheckEnd) { run?.checkResolved(serial: serial, end) }
        func abandonCheck() { asker.abandon() }
        func linkLost() { screen?.linkLost() }
        func trace(_ line: String) {
            switch traceLimit.admit(at: clock()) {
            case .line: tracer(line)
            case .limited: tracer("the rest of this second's lines are left out")
            case .left: break
            }
        }
    }
}
