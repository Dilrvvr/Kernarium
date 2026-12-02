// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import GuestHostCore
import Testing
@testable import Andarium

private final class Calls: @unchecked Sendable {
    private let lock = NSLock()
    private var items: [String] = []
    func add(_ item: String) { lock.withLock { items.append(item) } }
    var values: [String] { lock.withLock { items } }
}

/// The depth of the output's media cushion a launch states, and what the live
/// effects tell the runtime of it.
@MainActor
struct AudioCushionTests {
    @Test func aLaunchThatStatesNoDepthGetsTheDefaultAndOneThatStatesNoneGetsNone() {
        let name = AudioCushionLaunch.environmentName
        #expect(AudioCushionLaunch.milliseconds(in: [:]) == AudioCushionLaunch.defaultMilliseconds)
        #expect(AudioCushionLaunch.milliseconds(in: [name: "0"]) == 0)
        #expect(AudioCushionLaunch.milliseconds(in: [name: "6000"]) == 6000)
        #expect(AudioCushionLaunch.milliseconds(in: [name: "3000"]) == 3000)
        #expect(AudioCushionLaunch.milliseconds(in: [name: "60000"]) == AudioCushionLaunch.maximumMilliseconds)
        // A value that is no number, or negative, is no setting.
        #expect(AudioCushionLaunch.milliseconds(in: [name: "loud"]) == AudioCushionLaunch.defaultMilliseconds)
        #expect(AudioCushionLaunch.milliseconds(in: [name: "-1"]) == AudioCushionLaunch.defaultMilliseconds)
        #expect(AudioCushionLaunch.milliseconds(in: [name: ""]) == AudioCushionLaunch.defaultMilliseconds)
    }

    @Test func theDepthGoesToTheRuntimeWithTheModeAndOnlyWhenThereIsOne() {
        let calls = Calls()
        let queue = DispatchQueue(label: "test.cushion")
        let with = LiveMediaEffects(
            queue: queue, bound: GuestGPUHoldBound(), cushionMilliseconds: 6000,
            settingCushion: { calls.add("depth(\($0))"); return 0 }, commandingCushion: { _ in 0 }, microphone: { _ in })
        #expect(with.cushionMilliseconds == 6000)
        with.setAudioBackground(.media)
        #expect(calls.values == ["depth(6000)"])
        let without = LiveMediaEffects(
            queue: queue, bound: GuestGPUHoldBound(), cushionMilliseconds: 0,
            settingCushion: { calls.add("depth(\($0))"); return 0 }, commandingCushion: { _ in 0 }, microphone: { _ in })
        without.setAudioBackground(.media)
        #expect(calls.values == ["depth(6000)"], "with no cushion the runtime is told nothing of one")
    }

    @Test func theCommandsReachTheRuntimeAsTheirValues() {
        let calls = Calls()
        let effects = LiveMediaEffects(
            queue: DispatchQueue(label: "test.cushion"), bound: GuestGPUHoldBound(), cushionMilliseconds: 3000,
            settingCushion: { _ in 0 }, commandingCushion: { calls.add("command(\($0))"); return 0 }, microphone: { _ in })
        effects.sendCushionCommand(.hold)
        effects.sendCushionCommand(.resume)
        effects.sendCushionCommand(.flush)
        #expect(calls.values == ["command(1)", "command(2)", "command(3)"])
        #expect(CushionCommand.hold.rawValue == Int(KERNARIUM_RUNTIME_AUDIO_CUSHION_HOLD))
        #expect(CushionCommand.resume.rawValue == Int(KERNARIUM_RUNTIME_AUDIO_CUSHION_RESUME))
        #expect(CushionCommand.flush.rawValue == Int(KERNARIUM_RUNTIME_AUDIO_CUSHION_FLUSH))
    }
}
