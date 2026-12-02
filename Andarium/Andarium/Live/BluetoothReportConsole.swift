// SPDX-License-Identifier: GPL-2.0-or-later

#if ANDARIUM_BLUETOOTH && DEBUG

import Foundation

/// A development build's console report of the run's Bluetooth, for a harness
/// launch that states `ANDARIUM_BLUETOOTH_REPORT_SECONDS`
/// (`BluetoothReportLaunch`). While a normal run goes on it prints the report
/// the bug report carries (`BluetoothReport`: fixed words and counts, never a
/// name, an address, a UUID or a value) on the console every period, as one
/// group of lines, and once more when that run ends. A launch that states
/// nothing has no loop and prints no line, and neither does a run that is not
/// a normal one.
///
/// The loop is one task that holds this object weakly and waits on the
/// object's own clock, so it ends when no normal run goes on, at the run's
/// end and with the object, and never keeps it alive.
@MainActor
final class BluetoothReportConsole {
    /// The period the launch stated, nil for a launch that states none.
    private let period: Duration?
    private var loop: Task<Void, Never>?

    /// The report's text now, nil where the run has none to give.
    var report: () -> String? = { nil }
    /// Where a group of lines goes: the console. A test reads it instead.
    var emit: (String) -> Void = { print($0) }
    /// The wait between two groups. A test turns it by hand.
    var sleep: @MainActor (Duration) async -> Void = { try? await Task.sleep(for: $0) }

    init(period: Duration?) {
        self.period = period
    }

    isolated deinit {
        loop?.cancel()
    }

    /// Whether a normal run goes on now: the loop runs while it does and the
    /// launch stated a period, and not otherwise.
    func update(normalRun: Bool) {
        guard let period, normalRun else {
            stop()
            return
        }
        guard loop == nil else { return }
        let sleep = self.sleep
        loop = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                await sleep(period)
                guard !Task.isCancelled, let self else { return }
                self.printReport()
            }
        }
    }

    /// The run ends: the loop stops, and a normal run, the one the loop served,
    /// prints its report once more from what it still holds (the call comes
    /// before its Bluetooth ends). A run that was not normal prints nothing.
    func end() {
        let servedARun = loop != nil
        stop()
        if servedARun { printReport() }
    }

    private func stop() {
        loop?.cancel()
        loop = nil
    }

    private func printReport() {
        guard period != nil, let text = report() else { return }
        let group = ConsoleReport.bluetooth(text)
        if !group.isEmpty { emit(group) }
    }
}

#endif
