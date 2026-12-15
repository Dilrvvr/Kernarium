// SPDX-License-Identifier: GPL-2.0-or-later

#if DEBUG
import Foundation
import GuestHostCore

/// The scripted Apple Pencil of the tests: it plays a `GuestStylusScript` into
/// the display's own stylus handling as the view that holds the stylus, below
/// UIKit, so the state machine, the owner tokens and the runtime's stylus
/// device all run for real and no Pencil is needed. It belongs to debug builds
/// alone, as the other simulated input does; a Release build, which is the App
/// Store's, has neither this nor the script's parser.
///
/// The environment's `KERNARIUM_STYLUS_SCRIPT` names the script file (a
/// relative name is in the application's Documents folder). Each time the file
/// of that name plus `.start` appears the source removes it, reads the script
/// anew (a test rewrites it between runs) and plays it from the beginning,
/// ending the run before it if there is one. A run drives the view that held
/// the stylus when it began; a view that replaces it retires that view's token,
/// and the rest of the run is refused as a dismantled view's late callbacks
/// are. What the run does, and a script it cannot read, go to standard output.
@MainActor
final class GuestStylusScriptSource {
    static let shared = GuestStylusScriptSource()
    static let environmentName = "KERNARIUM_STYLUS_SCRIPT"

    private let script: URL?
    private weak var view: GuestMetalView?
    private var poller: Task<Void, Never>?
    private var run: Task<Void, Never>?

    private init() {
        script = Self.url(of: ProcessInfo.processInfo.environment[Self.environmentName])
    }

    private static func url(of value: String?) -> URL? {
        guard let value, !value.isEmpty else { return nil }
        if value.hasPrefix("/") { return URL(fileURLWithPath: value) }
        return FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first?
            .appendingPathComponent(value)
    }

    /// `view` took the stylus, or let it go.
    func view(_ view: GuestMetalView, hasStylus: Bool) {
        if hasStylus {
            self.view = view
            startPolling()
        } else if self.view === view {
            self.view = nil
        }
    }

    private func startPolling() {
        guard script != nil, poller == nil else { return }
        poller = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                self?.checkForStart()
                try? await Task.sleep(for: .milliseconds(100))
            }
        }
    }

    private func checkForStart() {
        guard let script else { return }
        let start = URL(fileURLWithPath: script.path + ".start")
        guard FileManager.default.fileExists(atPath: start.path) else { return }
        try? FileManager.default.removeItem(at: start)
        begin(script)
    }

    private func begin(_ file: URL) {
        run?.cancel()
        run = nil
        guard let text = try? String(contentsOf: file, encoding: .utf8) else {
            print("Kernarium: stylus script: cannot read \(file.lastPathComponent)")
            return
        }
        let steps: [GuestStylusScript.Step]
        switch GuestStylusScript.parse(text) {
        case .success(let parsed):
            steps = parsed.steps
        case .failure(let failure):
            print("Kernarium: stylus script: line \(failure.line): \(failure.reason)")
            return
        }
        guard let driver = view?.scriptedStylusRun() else {
            print("Kernarium: stylus script: no display holds the stylus")
            return
        }
        print("Kernarium: stylus script: start, \(steps.count) steps")
        run = Task { @MainActor in
            let clock = ContinuousClock()
            let began = clock.now
            for step in steps {
                if Task.isCancelled { return }
                let due = began + .milliseconds(step.milliseconds)
                if clock.now < due { try? await clock.sleep(until: due) }
                if Task.isCancelled { return }
                if let mark = driver.perform(step.command) {
                    print("Kernarium: stylus script: mark \(mark)")
                }
            }
            print("Kernarium: stylus script: end")
        }
    }
}
#endif
