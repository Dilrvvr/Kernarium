// SPDX-License-Identifier: GPL-2.0-or-later
// Opt-in stage 2b proof. An isolated Simulator guest, with audio output null,
// pairs before and after reboot. The probe reports a digest of its captured PCM.

#if targetEnvironment(simulator)
import AndariumCore
import AndariumCoreTestSupport
import CryptoKit
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

@MainActor
struct SpeechGuestProofTests {
    private static let probePackage = "org.example.andarium.speechprobe"

    @Test(.enabled(if: ProcessInfo.processInfo.environment["ANDARIUM_SPEECH_PROOF_TESTS"] == "1"),
          .timeLimit(.minutes(25)))
    func heldRelayPairsAndRendersAcrossGuestRestart() async throws {
        let environment = ProcessInfo.processInfo.environment
        try #require(environment["KERNARIUM_AUDIO_OUTPUT"] == "null")
        try #require(environment["ANDARIUM_GUEST_INSTANCE"] == "speech-proof")
        try #require(environment["ANDARIUM_START"] == nil)
        let probe = try #require(environment["ANDARIUM_SPEECH_PROBE_APK"])
        let mode = try #require(environment["ANDARIUM_SPEECH_PROBE_MODE"])
        try #require(!mode.isEmpty && mode.utf8.allSatisfy {
            (97...122).contains($0) || (48...57).contains($0) || $0 == 45
        })
        let system = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let manifest = try Data(contentsOf: system.appendingPathComponent(SystemFolder.manifest))
        let metadata = try #require(JSONSerialization.jsonObject(with: manifest) as? [String: Any])
        try #require(metadata["acceptance"] as? String == "unsigned-proof")
        let directory = AppEntry.guestDirectory(instance: "speech-proof")
        // The runner supplies a fresh instance and reaps it after the test.
        try #require(!FileManager.default.fileExists(atPath: directory.appendingPathComponent(InstanceFiles.dataDisk).path))

        let entry = AppEntry.fromArguments()
        let model = entry.makeModel()
        let runtime = try #require(model.driver as? LiveRuntime)
        runtime.speechOffered = true
        let pcm = Data((0..<4096).flatMap { index -> [UInt8] in
            index.isMultiple(of: 2) ? [0x34, 0x12] : [0x78, 0x56]
        })
        let digest = SHA256.hash(data: pcm).map { String(format: "%02x", $0) }.joined()
        let renderer = FakeSpeechRenderer()
        renderer.onRender = { [weak renderer] text, _, token in
            let output = text == "1." ? Data([1, 0]) : pcm
            renderer?.emit(.pcm(output, nonSilent: true), token: token)
            renderer?.emit(.finished, token: token)
        }
        runtime.makeSpeech = { SpeechBridge(renderer: renderer, voiceList: { [FakeSpeechVoices.english] }) }

        let lease = try await HostWindow.take()
        defer { lease.give() }
        lease.window.rootViewController = UIHostingController(rootView: RootView(entry: entry).environment(model))
        model.create(Guest(cores: 2, memoryMiB: 1536, capacityGiB: 8))
        try await wait(.seconds(60)) { model.busy == nil && model.guest != nil && model.alert == nil }
        model.start(.normal)
        do {
            let operations = try await waitForReadyGuest(runtime) { runtime.reachedBootCompleted }
            let selinux = try await operations.shell("getenforce", limit: .seconds(5))
            try #require(selinux.exitCode == 0 && selinux.text.trimmingCharacters(in: .whitespacesAndNewlines) == "Enforcing")
            let awake = try await operations.shell("input keyevent KEYCODE_WAKEUP && wm dismiss-keyguard", limit: .seconds(10))
            try #require(awake.exitCode == 0)
            try await operations.installApk(at: URL(fileURLWithPath: probe), update: { _ in })
            let bridge = try #require(runtime.speech)
            let priorEpoch = try await withPairedProbe(operations, bridge: bridge) { send in
                let epoch = try #require(bridge.connectionEpoch)
                let generation = try #require(bridge.generation)
                print("SPEECH_PROOF row 10 PASS: real engine paired generation=\(generation)")
                do {
                    let response = try await send(mode, 2)
                    let prefix = "INSTRUMENTATION_STATUS: pcm_sha256="
                    let line = try #require(response.split(separator: "\n").first { $0.hasPrefix(prefix) })
                    let captured = line.dropFirst(prefix.count).trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
                    try #require(captured == digest)
                    print("SPEECH_PROOF row 11 PASS: guest pcm_sha256=\(captured)")
                } catch {
                    try Task.checkCancellation()
                    Issue.record(error, "Row 11 did not capture the fake renderer's PCM")
                    if let stats = try? await operations.shell(
                        "dumpsys -t 2 activity service android.kernarium.speech/.SpeechService | grep '^host'",
                        limit: .seconds(5)
                    ) {
                        print("SPEECH_PROOF row 11 guest counters:\n\(stats.text)")
                    }
                }
                try await requireNoIllegalInstruction(operations)
                let running = try await operations.shell("pidof android.kernarium.speech", limit: .seconds(5))
                try #require(running.exitCode == 0 && !running.text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                // Drop the TTS client first so Android has no binding to re-establish after the stop.
                _ = try await send("release", 3)
                let stopped = try await operations.shell("am force-stop --user 0 android.kernarium.speech", limit: .seconds(15))
                try #require(stopped.exitCode == 0)
                return epoch
            }
            try await wait(.seconds(40)) {
                guard let epoch = bridge.connectionEpoch else { return false }
                return epoch > priorEpoch && bridge.generation == nil
            }
            let heldEpoch = try #require(bridge.connectionEpoch)
            let engine = try await operations.shell("pidof android.kernarium.speech", limit: .seconds(5))
            try #require(engine.exitCode == 1 && engine.text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            try #require(bridge.connectionEpoch == heldEpoch && bridge.generation == nil)
            let first = try await withPairedProbe(operations, bridge: bridge) { _ in
                try #require(bridge.connectionEpoch == heldEpoch)
                try #require(bridge.generation == UInt32(exactly: heldEpoch))
                let generation = try #require(bridge.generation)
                try await requireNoIllegalInstruction(operations)
                print("SPEECH_PROOF row 13 PASS: engine absent, then paired on held epoch=\(heldEpoch)")
                return generation
            }

            _ = try? await operations.shell("svc power reboot", limit: .seconds(15))
            let restarted = try await waitForReadyGuest(runtime) {
                runtime.reachedBootCompleted && runtime.operations.run != operations.run && bridge.generation != first
            }
            try await withPairedProbe(restarted, bridge: bridge) { _ in
                let second = try #require(bridge.generation)
                try #require(second > first)
                try await requireNoIllegalInstruction(restarted)
                print("SPEECH_PROOF row 12 PASS: reboot paired generation=\(second) previous=\(first)")
            }
        } catch {
            runtime.stopGuest()
            try? await wait(.seconds(120)) { !runtime.runActive }
            throw error
        }
        runtime.stopGuest()
        try await wait(.seconds(120)) { !runtime.runActive }
    }

    private func withPairedProbe<Output>(
        _ operations: AdbGuestOperations, bridge: SpeechBridge,
        exercise: (_ send: (String, Int) async throws -> String) async throws -> Output
    ) async throws -> Output {
        let package = Self.probePackage
        let receipt = "/data/local/tmp/andarium-speech-proof-\(UUID().uuidString).txt"
        let probe = Task {
            try await operations.shell(
                "am instrument --user 0 -w -r \(package)/.SpeechProbe > \(receipt) 2>&1", limit: .seconds(60))
        }
        defer { probe.cancel() }
        let command = "am broadcast --user 0 --receiver-foreground -a \(package).COMMAND -p \(package)"
        func send(_ mode: String, _ token: Int) async throws -> String {
            let sent = try await operations.shell("\(command) --es mode \(mode) --ei token \(token)", limit: .seconds(10))
            try #require(sent.exitCode == 0)
            let response = try await waitForReceipt(receipt, containing: "token=\(token)", operations)
            try #require(response.contains("verdict=PASS"))
            return response
        }
        do {
            _ = try await waitForReceipt(receipt, containing: "verdict=READY", operations)
            // Binding keeps the real engine up while the relay completes the handshake.
            _ = try await send("hold", 1)
            try await wait(.seconds(10)) { bridge.generation != nil }
            let output = try await exercise(send)
            _ = try await operations.shell("\(command) --es mode close", limit: .seconds(10))
            let result = try await probe.value
            try #require(result.exitCode == 0)
            _ = try await operations.shell("rm -- \(receipt)", limit: .seconds(5))
            return output
        } catch {
            _ = try? await operations.shell("\(command) --es mode close", limit: .seconds(5))
            _ = try? await operations.shell("rm -- \(receipt)", limit: .seconds(5))
            throw error
        }
    }

    private func requireNoIllegalInstruction(_ operations: AdbGuestOperations) async throws {
        let crashes = try await operations.shell("logcat -b crash -d -t 80", limit: .seconds(5))
        try #require(crashes.exitCode == 0)
        try #require(!crashes.text.contains("SIGILL"))
    }

    private func waitForReceipt(_ path: String, containing marker: String,
                                _ operations: AdbGuestOperations) async throws -> String {
        let deadline = ContinuousClock.now + .seconds(20)
        var last = ""
        while ContinuousClock.now < deadline {
            let result = try await operations.shell("cat \(path) 2>/dev/null", limit: .seconds(5))
            last = result.text
            let messages = result.text.components(separatedBy: "INSTRUMENTATION_STATUS_CODE:")
            for message in messages.dropLast() where message.contains(marker) { return message }
            try await Task.sleep(for: .milliseconds(500))
        }
        Issue.record("The speech probe did not send instrumentation status \(marker): \(last.suffix(700))")
        throw CancellationError()
    }

    private func waitForReadyGuest(_ runtime: LiveRuntime, booted: () -> Bool) async throws -> AdbGuestOperations {
        // sys.boot_completed can precede the unlock that lets Android deliver the probe broadcasts.
        let deadline = ContinuousClock.now + .seconds(300)
        try await wait(until: deadline, booted)
        let operations = runtime.operations
        while ContinuousClock.now < deadline {
            let state = try? await operations.shell("am get-started-user-state 0", limit: .seconds(5))
            if state?.exitCode == 0, state?.text.trimmingCharacters(in: .whitespacesAndNewlines) == "RUNNING_UNLOCKED" {
                return operations
            }
            try await Task.sleep(for: .milliseconds(250))
        }
        Issue.record("Android user 0 did not unlock in the boot window")
        throw CancellationError()
    }

    private func wait(_ limit: Duration, _ condition: () -> Bool) async throws {
        try await wait(until: ContinuousClock.now + limit, condition)
    }

    private func wait(until deadline: ContinuousClock.Instant, _ condition: () -> Bool) async throws {
        while !condition(), ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(100)) }
        try #require(condition())
    }
}
#endif
