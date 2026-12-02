// SPDX-License-Identifier: GPL-2.0-or-later

#if ANDARIUM_BLUETOOTH

import AndariumCore
import Foundation
import os

/// Where the session's lines go: the system log and the process's standard error. They carry counters, opcode numbers
/// and violation classes, never an address, a key, a name, a UUID, a value or advertising bytes.
nonisolated enum BluetoothLog {
    private static let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "Andarium", category: "bluetooth")

    static func write(_ line: String) {
        logger.notice("\(line, privacy: .public)")
        fputs(line + "\n", stderr)
    }
}

/// The Bluetooth of one run on the device: whether the run asked for it, the controller's identity, the session that
/// owns the radio and the guest's stream, and the latest snapshot the session pushed. `LiveRuntime` calls it where it
/// calls the other host features; nothing here exists in a build without `ANDARIUM_BLUETOOTH`.
final class BluetoothRun {
    private let queue = DispatchQueue(label: "com.imxieyi.andarium.bluetooth")
    private let identityFile: () -> URL
    private var session: BluetoothSession?
    private var identity: ControllerIdentity?
    private var snapshot: BluetoothSessionSnapshot?
    /// The session's snapshots on their way to the main queue: one replaceable value and one scheduled delivery, tagged
    /// with the run, so that the last snapshot of a run that ended can neither pile up while the main queue is busy
    /// nor overwrite the next run's.
    private let mailbox = SnapshotMailbox<BluetoothSessionSnapshot>()
    /// Whether this run asked the runtime for the Bluetooth host feature: fixed at the start, and still its fact after
    /// the run ended (the bug report of a run that has ended says what the run asked).
    private(set) var requested = false
    /// What the identity files were before the runtime's start prepared the installation, and the starts of this run
    /// that had no Bluetooth because nothing said the start used what the files hold.
    private var observation: IdentityObservation?
    private var unconfirmedStarts = 0
    private let authorization: () -> BluetoothAuthorization
    private let simulator: Bool
    /// Whether the launch offers Bluetooth LE (`BluetoothLEAvailability`): without it the run asks for nothing, whatever
    /// the guest stored, and the report says so.
    private let availability: () -> BluetoothLEAvailability

    /// `identityFile` is where the runtime keeps the installation's identity, whose sibling holds its Bluetooth address
    /// and salt. `authorization` and `simulator` are iOS's and the device's own, and a test's to set; `availability` is
    /// the launch's, off unless it is given.
    init(
        identityFile: @escaping () -> URL,
        authorization: @escaping () -> BluetoothAuthorization = { RadioMapping.currentAuthorization },
        simulator: Bool = BluetoothRun.inSimulator,
        availability: @escaping () -> BluetoothLEAvailability = { .off }
    ) {
        self.identityFile = identityFile
        self.authorization = authorization
        self.simulator = simulator
        self.availability = availability
    }

    static var inSimulator: Bool {
        #if targetEnvironment(simulator)
        true
        #else
        false
        #endif
    }

    /// The run begins: does it ask for Bluetooth. True only when the launch offers Bluetooth LE, the person's switch is
    /// on, iOS allows it, the Android release offers it, and the device is not the Simulator.
    func begin(switchOn: Bool, releaseOffers: Bool) -> Bool {
        endSession()
        // What the run before it said is no more: its late snapshot is refused, and the report has none until this
        // run's first arrives.
        _ = mailbox.beginRun()
        requested = BluetoothStart.requested(
            switchOn: switchOn, authorization: authorization(), releaseOffers: releaseOffers, compiledIn: true,
            simulator: simulator, availability: availability())
        identity = nil
        snapshot = nil
        unconfirmedStarts = 0
        // Before the runtime prepares the installation: the identity files and the data disk as they are now.
        observation = requested ? IdentityObservation.read(identityFile: identityFile()) : nil
        return requested
    }

    /// The runtime has prepared the installation (the guest's display exists): the identity is read once, and the
    /// session is made.
    func runStarted() {
        guard requested, session == nil, unconfirmedStarts == 0 else { return }
        let identity: ControllerIdentity
        switch ControllerIdentity.choose(identityFile: identityFile(), before: observation) {
        case .installation(let values):
            identity = values
        case .runOnly:
            identity = ControllerIdentity.runOnly()
        case .unconfirmed:
            // A usable pair is saved and nothing says this start used it: it may be another installation's, and the
            // guest would read its address. No controller for this start, and it is counted.
            unconfirmedStarts += 1
            BluetoothLog.write("bluetooth: the start's identity is not confirmed, no bluetooth for this start")
            return
        }
        self.identity = identity
        let queue = self.queue
        let mailbox = self.mailbox
        let run = mailbox.run
        session = BluetoothSession(
            opener: BluetoothConnector(), identity: identity, queue: queue, log: { BluetoothLog.write($0) },
            makeRadio: { CoreBluetoothRadio(queue: queue, clock: BluetoothSession.monotonicNanoseconds) },
            snapshots: { [weak self] snapshot in
                guard mailbox.post(snapshot, run: run) else { return }
                DispatchQueue.main.async { MainActor.assumeIsolated { self?.deliverSnapshot() } }
            })
    }

    /// The scheduled delivery: the latest snapshot of the current run.
    private func deliverSnapshot() {
        if let latest = mailbox.take() { snapshot = latest }
    }

    func update(running: Bool, booted: Bool, foreground: Bool) {
        session?.update(enabled: requested, running: running, booted: booted, foreground: foreground)
    }

    func guestRestarted() {
        session?.guestRestarted()
    }

    /// The run is over: the session releases the radio and the stream, and is let go.
    func end() {
        endSession()
    }

    private func endSession() {
        session?.update(enabled: requested, running: false, booted: false, foreground: false)
        session = nil
    }

    /// The controller's address and salt, which a text the guest printed must not carry: the installation's, or the
    /// run's own.
    func add(to identifiers: inout GuestIdentifiers) {
        guard let identity else { return }
        identifiers.add(controllerAddress: identity.addressOctets, salt: identity.saltText)
    }

    func reportEntry(switchOn: Bool, releaseOffers: Bool) -> BugReportArchive.Entry {
        let availability = availability()
        return BluetoothReport.entry(
            .init(
                // A stored switch is read as off without the launch's value, as the start reads it.
                switchOn: switchOn && availability.isOn, authorization: authorization(), releaseOffers: releaseOffers,
                requested: requested, session: snapshot, unconfirmedStarts: unconfirmedStarts,
                availability: availability))
    }
}

#endif
