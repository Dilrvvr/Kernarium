// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// The invariants of the clipboard host that a host-side test can check, held
/// over seeded random runs of every event the application can produce, and a
/// scan that every table row has code.
@MainActor
struct ClipboardHostInvariantTests {
    /// SplitMix64: the same seed is the same run.
    struct Generator {
        var state: UInt64

        mutating func next() -> UInt64 {
            state &+= 0x9E37_79B9_7F4A_7C15
            var value = state
            value = (value ^ (value >> 30)) &* 0xBF58_476D_1CE4_E5B9
            value = (value ^ (value >> 27)) &* 0x94D0_49BB_1331_11EB
            return value ^ (value >> 31)
        }

        mutating func below(_ bound: Int) -> Int { Int(next() % UInt64(bound)) }
        mutating func chance(_ percent: Int) -> Bool { below(100) < percent }
    }

    enum Variant {
        /// Every event.
        case full
        /// No Paste control: each Cmd-V press has exactly one outcome.
        case keysOnly
        /// Nothing ever copies on the phone and nothing pastes there: the two clipboards agree at rest.
        case noPhoneCopies
    }

    /// The violations one run saw, with the step they were seen at.
    final class Observation {
        var violations: [String] = []
        var inPaste = false
        var contentReadsOutsidePaste = 0
        var step = 0
        func violate(_ text: String) { violations.append("step \(step): \(text)") }
    }

    private static let texts = ["alpha", "beta gamma", "tab\tseparated", "line\nbreak", "日本語", "x"]

    private func run(seed: UInt64, variant: Variant, steps: Int = 140) -> [String] {
        var rng = Generator(state: seed)
        let kit = ClipboardKit()
        let observation = Observation()
        let host = kit.host
        let env = kit.env
        let guest = kit.guest

        // I1: the pasteboard is written only while phase Live.
        env.onWriteAsked = { [weak host] in
            if let host, host.phase != .live { observation.violate("pasteboard written while \(host.phase)") }
        }
        // I2: the content is asked for only inside paste(_:).
        env.onChordRead = {
            if !observation.inPaste { observation.contentReadsOutsidePaste += 1 }
        }
        // I9: a SET goes only on an open link to an eligible Android, and nothing but the hello before the link is open.
        env.onSend = { [unowned host] frame in
            switch frame.kind {
            case .set:
                if host.guestElig != .eligible || host.link != .open {
                    observation.violate("SET sent with guestElig \(host.guestElig), link \(host.link)")
                }
            case .helloH:
                break
            default:
                if host.link != .open { observation.violate("\(frame.kind) sent with link \(host.link)") }
            }
        }

        var physical = Set<UInt32>()
        var loads: [Int] = []
        var delivered = Set<UInt32>()
        var seenKeys = 0
        var taps = 0
        let usages = [
            ClipboardKit.command, ClipboardKit.rightCommand, ClipboardKit.v, ClipboardKit.v, ClipboardKit.a,
            ClipboardKit.c, ClipboardKit.shift, ClipboardKit.control,
        ]

        func keyOp() {
            let usage = usages[rng.below(usages.count)]
            if physical.contains(usage) {
                physical.remove(usage)
                _ = kit.keyUp(usage)
            } else {
                physical.insert(usage)
                if kit.keyDown(usage), usage == ClipboardKit.v, rng.chance(85) {
                    observation.inPaste = true
                    kit.paste()
                    observation.inPaste = false
                }
            }
        }

        for step in 0..<steps {
            observation.step = step
            // The pasteboard's service stops answering, and answers again later.
            if rng.chance(5) {
                env.holds.toggle()
                if !env.holds { env.answer() }
            }
            let choice = rng.below(variant == .noPhoneCopies ? 26 : 30)
            switch choice {
            case 0, 1: kit.androidCopies(Self.texts[rng.below(Self.texts.count)], sensitive: rng.chance(25))
            case 2:
                guest.copyOther()
                kit.rig.pump()
            case 3:
                guest.clearClip()
                kit.rig.pump()
            case 4:
                guest.setEligibility([.locked, .setup, .ineligible, .eligible, .eligible][rng.below(5)])
                kit.rig.pump()
            case 5:
                guest.startUserSwitch()
                kit.rig.pump()
                host.linkLost()
                guest.disconnect()
            case 6:
                guest.restartMonitor()
                host.linkLost()
            case 7:
                host.linkLost()
                guest.disconnect()
            case 8, 9:
                if host.link == .backoff {
                    if guest.elig == .switching { guest.finishUserSwitch() }
                    kit.rig.connect()
                }
            case 10:
                env.dropWaiting()
                host.willResignActive()
                kit.rig.pump()
            case 11:
                host.didBecomeActive()
                kit.rig.pump()
            case 12:
                host.responderChanged(rng.chance(70))
                kit.rig.pump()
            case 13:
                physical.removeAll()
                host.hardwareKeysReleased()
                kit.rig.pump()
            case 14, 15, 16, 17, 18, 19:
                keyOp()
                if rng.chance(50) { kit.rig.pump() }
            case 20:
                observation.inPaste = true
                kit.paste()
                observation.inPaste = false
            case 21, 22:
                kit.rig.wait(Int64(rng.below(3000)))
            case 23, 24:
                kit.rig.pump()
            case 25:
                guest.holdEchoes.toggle()
                if !guest.holdEchoes { kit.rig.releaseEchoes() }
            case 26, 27:
                switch rng.below(3) {
                case 0: env.copyElsewhere(Self.texts[rng.below(Self.texts.count)])
                case 1: env.copyNonText()
                default: env.clearElsewhere()
                }
            default:
                if variant == .full {
                    if rng.chance(55) {
                        taps += 1
                        if let number = host.pasteControlActivated() { loads.append(number) }
                    } else if !loads.isEmpty {
                        let number = loads.remove(at: rng.below(loads.count))
                        let body =
                            rng.chance(85) ? ClipboardFrame.Body(plain: Self.texts[rng.below(Self.texts.count)]) : nil
                        host.pasteControlLoaded(tapNo: number, body: body)
                    }
                    kit.rig.pump()
                } else {
                    host.setGuestPaused(rng.chance(50))
                }
            }

            // I8: no deadline is left behind the clock.
            if let wake = host.nextWake, wake <= env.now {
                observation.violate("a deadline at \(wake) is due at \(env.now)")
            }
            // I6: nothing queued is delivered under an old tag.
            if host.staleDeliveries != 0 { observation.violate("a stale key was delivered") }
            // K3: a key-up reaches Android only for a key Android has down.
            for key in env.keys[seenKeys...] {
                if key.pressed {
                    delivered.insert(key.usage)
                } else if delivered.remove(key.usage) == nil {
                    observation.violate("key-up \(key.usage) with no down")
                }
            }
            seenKeys = env.keys.count
        }

        // Quiescence: everything released, the link up, nothing held back.
        observation.step = steps
        for usage in physical.sorted() { _ = kit.keyUp(usage) }
        physical.removeAll()
        host.setGuestPaused(false)
        env.holds = false
        env.answer()
        guest.holdEchoes = false
        for number in loads { host.pasteControlLoaded(tapNo: number, body: nil) }
        kit.rig.releaseEchoes()
        if guest.elig == .switching { guest.finishUserSwitch() }
        guest.setEligibility(.eligible)
        kit.rig.pump()
        if host.link != .open { kit.rig.wait(40_000) }
        if host.link == .backoff { kit.rig.connect() }
        host.didBecomeActive()
        host.responderChanged(true)
        kit.rig.pump()
        kit.rig.wait(15_000)

        var problems = observation.violations
        if observation.contentReadsOutsidePaste != 0 {
            problems.append("\(observation.contentReadsOutsidePaste) content reads outside paste")
        }
        if !kit.rig.codecFailures.isEmpty { problems.append("codec failures \(kit.rig.codecFailures)") }
        if host.link != .open { problems.append("link \(host.link) after the settle") }
        if host.phase != .live { problems.append("phase \(host.phase) after the settle") }
        if host.set != nil { problems.append("a SET is still open") }
        if !host.queue.isEmpty { problems.append("the queue holds \(host.queue.count)") }
        if host.injecting != nil { problems.append("a paste is still injecting") }
        if host.loading != nil || host.waitingTap != nil { problems.append("a tap is still open") }
        if host.metaDown || !host.androidDown.isEmpty {
            problems.append("Android still holds \(host.androidDown) meta \(host.metaDown)")
        }
        // I6: every key Android was given is up again.
        if !kit.held.isEmpty { problems.append("keys held at rest: \(kit.held.sorted())") }
        // I3: each Cmd-V press has one outcome, a Ctrl+V or a failure.
        let presses = env.traces.filter { $0 == "K5p" }.count
        let injected = env.traces.filter { $0 == "K7" }.count
        switch variant {
        case .keysOnly, .noPhoneCopies:
            if presses != injected + env.failures {
                problems.append("\(presses) presses, \(injected) pastes, \(env.failures) failures")
            }
        case .full:
            if presses > injected + env.failures {
                problems.append("\(presses) presses, \(injected) pastes, \(env.failures) failures")
            }
            if env.confirmations > taps { problems.append("\(env.confirmations) confirmations for \(taps) taps") }
        }
        // I5(b): with nothing copied on the phone, the pasteboard has Android's text.
        if variant == .noPhoneCopies, guest.elig == .eligible, guest.seq > 0, guest.clipMadeEligible,
            guest.clip.state == .text, !guest.clip.sensitive
        {
            if env.text != guest.clip.body?.plain {
                problems.append(
                    "the pasteboard holds \(String(describing: env.text)), Android \(String(describing: guest.clip.body?.plain))"
                )
            }
        }
        return problems
    }

    private func check(_ variant: Variant, seeds: ClosedRange<UInt64>) {
        for seed in seeds {
            let problems = run(seed: seed, variant: variant)
            #expect(problems.isEmpty, "seed \(seed): \(problems.prefix(3))")
        }
    }

    @Test func theInvariantsHoldOverRandomRuns() { check(.full, seeds: 1...400) }
    @Test func eachPressHasOneOutcomeOverRandomRuns() { check(.keysOnly, seeds: 1000...1400) }
    @Test func theTwoClipboardsAgreeAtRestWhenOnlyAndroidCopies() { check(.noPhoneCopies, seeds: 2000...2400) }

    @Test func aRunWithTheCapabilityOffDoesNothing() {
        // I1 and I9 under S Off: the host never opens a link, sends, writes or reads.
        let kit = ClipboardKit(capability: false, up: false)
        kit.rig.boot()
        kit.rig.activate()
        kit.paste()
        _ = kit.keyDown(ClipboardKit.command)
        _ = kit.keyDown(ClipboardKit.v)
        _ = kit.keyUp(ClipboardKit.v)
        _ = kit.keyUp(ClipboardKit.command)
        _ = kit.host.pasteControlActivated()
        kit.env.copyElsewhere("phone")
        kit.rig.wait(60_000)
        #expect(kit.env.openLinkCalls == 0)
        #expect(kit.env.sent.isEmpty)
        #expect(kit.env.writes.isEmpty)
        #expect(kit.env.contentReads == 0)
        #expect(kit.host.nextWake == nil)
        #expect(!kit.host.claimsPaste)
    }

    // MARK: The table

    private static let rowIDs = [
        "H0a", "H1", "H2", "H3a", "H3b", "H4", "H5", "H6", "H8", "H8x", "H9a", "H9b", "H9c", "H9r", "H11a", "H11b",
        "H11w", "H12a", "H12b", "H12x", "H13", "H13n", "H14", "H14x", "H15e", "H15g", "H15m", "H15q", "H15r", "H15s",
        "H16", "H17", "H17'", "H18", "K1", "K1'", "K2", "K3", "K4", "K5", "K5p", "K5r", "K5x", "K6", "K7", "K8", "K9",
        "C1a", "C1b", "C1x", "C3", "P-apply", "P-release", "P-clear", "P-mark", "P-invalidate", "P-flush", "P-overflow",
        "P-sendSet", "P-startTap",
    ]

    private func machineSource() throws -> String {
        let here = URL(fileURLWithPath: #filePath)
        let directory = here.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("Sources/AndariumCore/Clipboard")
        let files = try FileManager.default.contentsOfDirectory(atPath: directory.path)
            .filter { $0.hasPrefix("ClipboardHost") && $0.hasSuffix(".swift") }.sorted()
        #expect(files.count >= 3)
        return try files.map { try String(contentsOf: directory.appendingPathComponent($0), encoding: .utf8) }
            .joined(separator: "\n")
    }

    @Test func everyRowOfTheTablesIsNamedBesideItsCode() throws {
        let source = try machineSource()
        for id in Self.rowIDs {
            let pattern = "(?<![A-Za-z0-9-])" + NSRegularExpression.escapedPattern(for: id) + "(?![A-Za-z0-9'])"
            let found = source.range(of: pattern, options: .regularExpression) != nil
            #expect(found, "no code is marked \(id)")
        }
    }

    @Test func thereIsNoOutOfBandHostHello() throws {
        // The design has no H0b: nothing starts the link at boot besides H0a and H1.
        let source = try machineSource()
        #expect(source.range(of: "H0b") == nil)
    }
}
