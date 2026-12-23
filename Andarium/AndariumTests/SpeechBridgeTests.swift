// SPDX-License-Identifier: GPL-2.0-or-later
// Speech pairing, live runtime edges, and privacy over a socket pair.

import AndariumCore
import AndariumCoreTestSupport
import AVFoundation
import Darwin
import Foundation
import os
import OSLog
import Synchronization
import Testing
import UIKit
@testable import Andarium

@MainActor
@Suite(.serialized)
final class SpeechBridgeTests {
    private typealias Wire = SpeechProtocol
    private typealias Frame = Wire.Frame

    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    @Test func pairsPrewarmsAndReturnsPCMWithoutKeepingRequestText() async throws {
        let guest = FakeSpeechGuest()
        let renderer = FakeSpeechRenderer()
        renderer.onRender = { [weak renderer] text, _, _ in
            if text == "1." {
                renderer?.emit(.pcm(Data([1, 0]), nonSilent: true))
                renderer?.emit(.finished)
            }
        }
        let bridge = SpeechBridge(opener: guest, renderer: renderer, recording: { false },
                                  voiceList: { FakeSpeechVoices.all })
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        #expect(bridge.generation == generation)
        try peer.send(Frame(generation: generation, body: .reader(false)))
        try peer.send(Frame(generation: generation, body: .prewarm(["ja-JP", "en-US"])))
        // One render for each of the two synthesizers.
        try await until { renderer.tokens.count == 2 }
        #expect(renderer.selected.map(\.tag) == ["en-US", "en-US"])

        let canary = UUID().uuidString
        let log = try OSLogStore(scope: .currentProcessIdentifier)
        let start = log.position(date: Date())
        try peer.speak(generation, request: 1, text: canary)
        let ack = try await peer.read()
        #expect(ack.body == .accepted(.warm))
        let pcm = Data([0x34, 0x12, 0x78, 0x56])
        renderer.emit(.pcm(pcm, nonSilent: true))
        renderer.emit(.finished)
        #expect(try await peer.read().body == .pcm(pcm))
        #expect(try await peer.read().body == .done(.complete, sentSamples: 2))

        let inLog = try log.getEntries(at: start).contains { $0.composedMessage.contains(canary) }
        let preferences = UserDefaults.standard.dictionaryRepresentation()
        let inPreferences = String(describing: preferences).contains(canary)
        let record = bridge.counters.counts
        #expect(!inLog && !inPreferences && !String(describing: record).contains(canary))
    }

    @Test func theEngineLoadsWhileTheGuestBootsAndYieldsToItsSession() async throws {
        let guest = FakeSpeechGuest()
        let renderer = FakeSpeechRenderer()
        var texts: [String] = []
        renderer.onRender = { text, _, _ in texts.append(text) }
        let bridge = SpeechBridge(
            opener: guest, renderer: renderer, recording: { false },
            voiceList: { FakeSpeechVoices.all }, startupTags: { ["zh-CN", "en-US"] })
        bridge.attach(hint: SpeechUseHint(take: { true }, note: {}))
        bridge.guestWillStart()
        defer { bridge.end() }
        try await until { renderer.tokens.count == 1 }
        #expect(renderer.selected.map(\.tag) == ["zh-CN"] && texts == ["1."])
        // The guest's session comes first: the render ends and the second tag does not start.
        bridge.setAskable(true)
        let peer = try await connect(guest)
        try await until { renderer.prewarmsCancelled == [1] }
        _ = try await pair(peer)
        #expect(renderer.tokens == [1])
    }

    /// One run of a guest's data: its bridge takes the hint from the files at its start, as the runtime makes it.
    private func warmedRun(
        _ files: InstanceFiles, askable: Bool,
        _ body: (SpeechBridge, FakeSpeechRenderer, FakeSpeechGuest) async throws -> Void
    ) async throws {
        let guest = FakeSpeechGuest()
        let renderer = FakeSpeechRenderer()
        renderer.onRender = { [weak renderer] text, _, _ in
            if text == "1." {
                renderer?.emit(.pcm(Data([1, 0]), nonSilent: true))
                renderer?.emit(.finished)
            }
        }
        let bridge = SpeechBridge(
            opener: guest, renderer: renderer, recording: { false },
            voiceList: { FakeSpeechVoices.all }, startupTags: { ["zh-CN", "en-US"] })
        bridge.attach(hint: SpeechUseHint(files: files))
        bridge.setAskable(askable)
        bridge.guestWillStart()
        defer { bridge.end() }
        try await body(bridge, renderer, guest)
    }

    @Test func theEngineWarmsAtTheGuestsStartOnceAfterAnEarlierPairingAndAnEngineThatNeverPairedRendersNothing()
        async throws
    {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let files = InstanceFiles(directory: directory)

        // An install on eSpeak: Android's engine never pairs, and the app renders nothing, however long it waits.
        try await warmedRun(files, askable: false) { _, renderer, _ in
            try await Task.sleep(for: .milliseconds(150))
            #expect(renderer.tokens.isEmpty && renderer.preparedVoiceIDs.isEmpty)
        }
        #expect(!files.speechUsedBefore)

        // An open relay with nobody behind it is not a pairing.
        try await warmedRun(files, askable: true) { bridge, renderer, guest in
            let silent = try await connect(guest)
            try await Task.sleep(for: .milliseconds(150))
            #expect(renderer.tokens.isEmpty && !files.speechUsedBefore && bridge.generation == nil)
            withExtendedLifetime(silent) {}
        }

        // The run in which the engine pairs writes the hint at the pairing.
        try await warmedRun(files, askable: true) { bridge, renderer, guest in
            let peer = try await connect(guest)
            #expect(!files.speechUsedBefore)
            _ = try await pair(peer)
            #expect(files.speechUsedBefore && bridge.generation != nil)
            // Once for the run: a second pairing writes nothing new.
            try FileManager.default.removeItem(at: files.speechUsed)
            let again = try await pairAgain(bridge, guest)
            withExtendedLifetime((peer, again, renderer)) {}
            #expect(!files.speechUsedBefore)
        }

        // The next run reads the hint, takes it, and loads the engine while the guest boots.
        files.noteSpeechUsed()
        try await warmedRun(files, askable: false) { _, renderer, _ in
            #expect(!files.speechUsedBefore)
            try await until { renderer.tokens.count == 2 }
            #expect(renderer.selected.map(\.tag) == ["zh-CN", "en-US"])
        }
        // Android's engine was changed since and paired in no run: that start loaded it once for nothing, the hint
        // is gone, and the run after it renders nothing.
        #expect(!files.speechUsedBefore)
        try await warmedRun(files, askable: false) { _, renderer, _ in
            try await Task.sleep(for: .milliseconds(150))
            #expect(renderer.tokens.isEmpty)
        }
    }

    @Test func aHintThatCannotBeTakenIsNeverUsedSoTheEngineDoesNotLoadAtEveryStart() async throws {
        for run in 0..<3 {
            let guest = FakeSpeechGuest()
            let renderer = FakeSpeechRenderer()
            let bridge = SpeechBridge(
                opener: guest, renderer: renderer, recording: { false },
                voiceList: { FakeSpeechVoices.all }, startupTags: { ["zh-CN", "en-US"] })
            // The file stays where it is and its removal fails, which `InstanceFiles.takeSpeechUsed` reports as no hint.
            bridge.attach(hint: SpeechUseHint(take: { false }, note: {}))
            bridge.guestWillStart()
            try await Task.sleep(for: .milliseconds(100))
            #expect(renderer.tokens.isEmpty && renderer.preparedVoiceIDs.isEmpty, "start \(run)")
            bridge.end()
        }
    }

    @Test func theConnectionsLossTakesTheHintBackAndTheNextPairingWritesItAgainButTheAppsOwnCloseDoesNot() async throws
    {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let files = InstanceFiles(directory: directory)
        try await warmedRun(files, askable: true) { bridge, _, guest in
            let first = try await connect(guest)
            _ = try await pair(first)
            #expect(files.speechUsedBefore)
            // The app stops asking, as when it is not in front: the engine is still there, and the hint stays.
            bridge.setAskable(false)
            try await until { !bridge.connected }
            #expect(files.speechUsedBefore)
            bridge.setAskable(true)
            let second = try await connect(guest)
            _ = try await pair(second)
            #expect(files.speechUsedBefore)
            // Android's end of the connection ends, as when the engine is changed: the hint goes at once.
            second.close()
            try await until { !files.speechUsedBefore }
            // The app connects again; a pairing writes the hint again.
            let third = try await connect(guest)
            _ = try await pair(third)
            #expect(files.speechUsedBefore)
            withExtendedLifetime(first) {}
        }
        // The run after one that ended with a pairing loads the engine, and when the engine is lost in that run the
        // run after it starts without the hint.
        try await warmedRun(files, askable: false) { bridge, renderer, guest in
            try await until { renderer.tokens.count == 2 }
            #expect(!files.speechUsedBefore)
            bridge.setAskable(true)
            let peer = try await connect(guest)
            _ = try await pair(peer)
            #expect(files.speechUsedBefore)
            peer.close()
            try await until { !files.speechUsedBefore }
        }
        try await warmedRun(files, askable: false) { _, renderer, _ in
            try await Task.sleep(for: .milliseconds(150))
            #expect(renderer.tokens.isEmpty)
        }
    }

    private func pairAgain(_ bridge: SpeechBridge, _ guest: FakeSpeechGuest) async throws -> Peer? {
        // The same bridge, a second socket: setAskable off and on closes the first.
        bridge.setAskable(false)
        bridge.setAskable(true)
        let peer = try await connect(guest)
        _ = try await pair(peer)
        return peer
    }

    @Test func theVoiceAPersonChoseInVoiceOverSpeaksItsLanguageOnlyWhileVoiceOverRuns() async throws {
        let guest = FakeSpeechGuest()
        let renderer = FakeSpeechRenderer()
        renderer.onRender = { [weak renderer] text, _, _ in
            if text == "1." {
                renderer?.emit(.pcm(Data([1, 0]), nonSilent: true))
                renderer?.emit(.finished)
            }
        }
        let work = SpeechHostResources()
        let notifications = NotificationCenter()
        let tingting = SpeechVoice(identifier: "tingting", tag: "zh-CN", quality: .standard, systemChoice: true)
        let limu = SpeechVoice(identifier: "limu", tag: "zh-CN", quality: .standard)
        let synth = VoiceOverSynthesizer(chosen: "limu")
        var running = true
        let bridge = SpeechBridge(
            opener: guest, renderer: renderer, work: work, center: notifications, recording: { false },
            voiceList: { [FakeSpeechVoices.english, tingting, limu] },
            follow: .init(
                makeSynthesizer: { synth }, voiceOverRunning: { running }, phoneLanguage: { "zh-CN" },
                sleep: { _ in }, utterance: VoiceOverSynthesizer.utterance))
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        try await until { work.voices.followed == "limu" }
        // The guest's own pre-warm already warms the voice that will speak.
        try peer.send(Frame(generation: generation, body: .prewarm(["zh-CN"])))
        try await until { renderer.selected.count >= 2 }
        #expect(Set(renderer.selected.map(\.identifier)) == ["limu"])

        func speakChinese(_ request: UInt32) async throws {
            try peer.send(
                Frame(
                    generation: generation, request: request, chunk: 1,
                    body: .speak(.init(rate: 100, pitch: 100, tag: "zh-CN", text: "Synthetic."))))
            _ = try await peer.read()
            try peer.send(Frame(generation: generation, request: request, chunk: 0, body: .stop))
            _ = try await peer.read()
        }
        try await speakChinese(1)
        #expect(renderer.selected.last?.identifier == "limu" && renderer.selected.last?.systemChoice == false)
        running = false
        notifications.post(name: UIAccessibility.voiceOverStatusDidChangeNotification, object: nil)
        try await until { work.voices.followed == nil }
        try await speakChinese(2)
        #expect(renderer.selected.last?.identifier == "tingting")
        // The follower never touched the renderer's synthesizers: it renders on its own.
        #expect(Set(synth.writes.map(\.assistive)) == [true, false])
    }

    @Test func aRequestForSpeechStopsTheSearchForTheVoiceWithoutDelayingIt() async throws {
        let guest = FakeSpeechGuest()
        let renderer = FakeSpeechRenderer()
        renderer.onRender = { [weak renderer] text, _, _ in
            if text == "1." {
                renderer?.emit(.pcm(Data([1, 0]), nonSilent: true))
                renderer?.emit(.finished)
            }
        }
        let tingting = SpeechVoice(identifier: "tingting", tag: "zh-CN", quality: .standard, systemChoice: true)
        let synth = VoiceOverSynthesizer(chosen: "tingting")
        synth.hold = true
        let bridge = SpeechBridge(
            opener: guest, renderer: renderer, recording: { false },
            voiceList: { [FakeSpeechVoices.english, tingting] },
            follow: .init(
                makeSynthesizer: { synth }, voiceOverRunning: { true }, phoneLanguage: { "zh-CN" },
                sleep: { _ in }, utterance: VoiceOverSynthesizer.utterance))
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        try await until { !synth.writes.isEmpty }
        let stops = synth.stops
        try peer.send(Frame(generation: generation, body: .prewarm(["en-US"])))
        // The request reaches the renderer at once, and the search yields to it.
        try await until { renderer.tokens.count == 2 && synth.stops > stops }
        #expect(renderer.selected.map(\.tag) == ["en-US", "en-US"])
    }

    @Test func theSearchForTheVoiceWaitsForAGuestThatCanAskForSpeech() async throws {
        let renderer = FakeSpeechRenderer()
        let notifications = NotificationCenter()
        let tingting = SpeechVoice(identifier: "tingting", tag: "zh-CN", quality: .standard, systemChoice: true)
        let synth = VoiceOverSynthesizer(chosen: "tingting")
        let bridge = SpeechBridge(
            opener: FakeSpeechGuest(), renderer: renderer, center: notifications, recording: { false },
            voiceList: { [FakeSpeechVoices.english, tingting] },
            follow: .init(
                makeSynthesizer: { synth }, voiceOverRunning: { true }, phoneLanguage: { "zh-CN" },
                sleep: { _ in }, utterance: VoiceOverSynthesizer.utterance))
        bridge.guestWillStart()
        defer { bridge.end() }
        // An install whose guest never asks for the engine has no use for VoiceOver's voice.
        notifications.post(name: UIAccessibility.voiceOverStatusDidChangeNotification, object: nil)
        notifications.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        try await Task.sleep(for: .milliseconds(150))
        #expect(synth.writes.isEmpty && synth.stops == 0)
    }

    @MainActor
    private final class FollowRun {
        let guest = FakeSpeechGuest()
        let renderer = FakeSpeechRenderer()
        let synth: VoiceOverSynthesizer
        let notifications = NotificationCenter()
        let work: SpeechHostResources
        var running = true
        var offset: TimeInterval = 0
        private(set) var made = 0
        private(set) var bridge: SpeechBridge!

        init(chosen: String = "limu", work: SpeechHostResources? = nil) {
            synth = VoiceOverSynthesizer(chosen: chosen)
            self.work = work ?? SpeechHostResources()
            renderer.onRender = { [weak renderer] text, _, _ in
                if text == "1." {
                    renderer?.emit(.pcm(Data([1, 0]), nonSilent: true))
                    renderer?.emit(.finished)
                }
            }
            bridge = SpeechBridge(
                opener: guest, renderer: renderer, work: self.work, center: notifications,
                now: { [weak self] in SpeechClock.now() + (self?.offset ?? 0) }, recording: { false },
                voiceList: { [FakeSpeechVoices.english, Self.tingting, Self.limu] },
                follow: .init(
                    makeSynthesizer: { [weak self] in
                        self?.made += 1
                        return self?.synth ?? VoiceOverSynthesizer(chosen: "")
                    }, voiceOverRunning: { [weak self] in self?.running ?? false }, phoneLanguage: { "zh-CN" },
                    sleep: { _ in }, utterance: VoiceOverSynthesizer.utterance))
        }

        static let tingting = SpeechVoice(identifier: "tingting", tag: "zh-CN", quality: .standard, systemChoice: true)
        static let limu = SpeechVoice(identifier: "limu", tag: "zh-CN", quality: .standard)
        var renders: Int { renderer.tokens.count + synth.writes.count }
    }

    @Test func theSearchForTheVoiceBeginsOnlyOnceAndroidsSpeechEnginePaired() async throws {
        let run = FollowRun()
        run.bridge.setAskable(true)
        run.bridge.guestWillStart()
        defer { run.bridge.end() }
        // The relay accepts before any engine is behind it, as it does for an install on eSpeak: nothing renders.
        let silent = try await connect(run.guest)
        try await Task.sleep(for: .milliseconds(200))
        #expect(run.renders == 0 && run.made == 0 && run.work.voices.followed == nil)
        #expect(run.bridge.generation == nil)
        // The engine's hello is the pairing, and the search follows it.
        _ = try await pair(silent)
        try await until { run.work.voices.followed == "limu" }
        #expect(run.made == 1 && !run.synth.writes.isEmpty)
    }

    @Test func theSearchForTheVoiceWaitsWhileTheAppIsNotActiveAndEndsWhenItResigns() async throws {
        let run = FollowRun()
        run.bridge.setAskable(true)
        run.bridge.guestWillStart()
        defer { run.bridge.end() }
        // The app resigns before the engine pairs: nothing is searched for, whatever else happens.
        run.notifications.post(name: UIApplication.willResignActiveNotification, object: nil)
        let peer = try await connect(run.guest)
        _ = try await pair(peer)
        run.notifications.post(name: UIAccessibility.voiceOverStatusDidChangeNotification, object: nil)
        try await Task.sleep(for: .milliseconds(150))
        #expect(run.synth.writes.isEmpty && run.work.voices.followed == nil)
        // It begins when the app is active again, and a search that is running when the app resigns stops there.
        run.synth.hold = true
        run.notifications.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        try await until { run.synth.writes.count == 1 }
        let stops = run.synth.stops
        run.notifications.post(name: UIApplication.willResignActiveNotification, object: nil)
        #expect(run.synth.stops > stops)
        run.synth.hold = false
        try await Task.sleep(for: .milliseconds(150))
        #expect(run.synth.writes.count == 1 && run.work.voices.followed == nil)
        run.notifications.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        try await until { run.work.voices.followed == "limu" }
        // A choice that was found stays while the app is away.
        run.notifications.post(name: UIApplication.willResignActiveNotification, object: nil)
        try await Task.sleep(for: .milliseconds(100))
        #expect(run.work.voices.followed == "limu")
    }

    @Test func aNewBridgeOnTheSameResourcesStartsWithoutTheVoiceTheLastOneFound() async throws {
        let first = FollowRun()
        first.bridge.setAskable(true)
        first.bridge.guestWillStart()
        let peer = try await connect(first.guest)
        _ = try await pair(peer)
        try await until { first.work.voices.followed == "limu" }
        first.bridge.end()
        #expect(first.work.voices.followed == nil)
        // Even a choice that was left behind does not outlive the bridge that made it.
        first.work.voices.follow("limu")
        let second = FollowRun(chosen: "tingting", work: first.work)
        #expect(second.work.voices.followed == nil)
        second.bridge.setAskable(true)
        second.bridge.guestWillStart()
        defer { second.bridge.end() }
        let again = try await connect(second.guest)
        #expect(second.work.voices.followed == nil)
        _ = try await pair(again)
        try await until { second.work.voices.followed == "tingting" }
        #expect(!second.synth.writes.isEmpty)
        withExtendedLifetime(peer) {}
    }

    @Test func theVoiceIsWithdrawnWhileTheGuestIsAwayAndFoundAgainByTheNextEngine() async throws {
        let run = FollowRun()
        run.bridge.setAskable(true)
        run.bridge.guestWillStart()
        defer { run.bridge.end() }
        let peer = try await connect(run.guest)
        _ = try await pair(peer)
        try await until { run.work.voices.followed == "limu" }
        // A pause closes the connection. The voice VoiceOver speaks with may change while the app is away.
        run.bridge.setAskable(false)
        try await until { run.work.voices.followed == nil }
        run.synth.chosen = "tingting"
        run.notifications.post(name: UIAccessibility.voiceOverStatusDidChangeNotification, object: nil)
        let renders = run.synth.writes.count
        try await Task.sleep(for: .milliseconds(100))
        #expect(run.work.voices.followed == nil && run.synth.writes.count == renders)
        run.bridge.setAskable(true)
        let next = try await connect(run.guest)
        _ = try await pair(next)
        try await until { run.work.voices.followed == "tingting" }
        withExtendedLifetime(peer) {}
    }

    @Test func noSearchRunsBesideSpeechAndItStartsAgainWhenSpeechEnds() async throws {
        let run = FollowRun()
        run.bridge.setAskable(true)
        run.bridge.guestWillStart()
        defer { run.bridge.end() }
        let peer = try await connect(run.guest)
        let generation = try await pair(peer)
        try await until { run.work.voices.followed == "limu" }
        let renders = run.synth.writes.count
        try peer.speak(generation, request: 1)
        _ = try await peer.read()
        // The app returns to the foreground while a chunk renders: the voice is withdrawn and nothing renders.
        run.notifications.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        try await Task.sleep(for: .milliseconds(150))
        #expect(run.work.voices.followed == nil && run.synth.writes.count == renders && run.synth.stops == 0)
        run.renderer.emit(.pcm(Data([1, 0]), nonSilent: true))
        run.renderer.emit(.finished)
        _ = try await peer.read()
        _ = try await peer.read()
        try await until { run.work.voices.followed == "limu" }
        #expect(run.synth.writes.count > renders)
    }

    @Test func aMemoryWarningStopsAndDropsTheSearchAndItBeginsAgainAfterTheHold() async throws {
        let run = FollowRun()
        run.synth.hold = true
        run.bridge.setAskable(true)
        run.bridge.guestWillStart()
        defer { run.bridge.end() }
        let peer = try await connect(run.guest)
        _ = try await pair(peer)
        try await until { run.synth.writes.count == 1 }
        run.bridge.memoryWarning()
        #expect(run.synth.stops == 1)
        // Nothing starts during the hold, and the search that follows it makes a synthesizer of its own.
        try await Task.sleep(for: .milliseconds(100))
        #expect(run.synth.writes.count == 1 && run.made == 1)
        run.synth.hold = false
        run.offset = 11
        run.bridge.refresh()
        try await until { run.work.voices.followed == "limu" }
        #expect(run.made == 2)
        withExtendedLifetime(peer) {}
    }

    @Test func aBridgeWithoutStartupTagsRendersNothingBeforeTheGuest() async throws {
        let renderer = FakeSpeechRenderer()
        let bridge = SpeechBridge(
            opener: FakeSpeechGuest(), renderer: renderer, recording: { false },
            voiceList: { FakeSpeechVoices.all })
        bridge.guestWillStart()
        defer { bridge.end() }
        try await Task.sleep(for: .milliseconds(100))
        #expect(renderer.tokens.isEmpty && renderer.preparedVoiceIDs.isEmpty)
    }

    @Test func slowInventoryLeavesTheMainActorAvailableDuringPairing() async throws {
        let started = Mutex(false)
        let completedOnMain = Mutex<Bool?>(nil)
        let release = DispatchSemaphore(value: 0)
        let guest = FakeSpeechGuest()
        let bridge = SpeechBridge(opener: guest, renderer: FakeSpeechRenderer(), recording: { false },
                                  voiceList: {
            started.withLock { $0 = true }
            _ = release.wait(timeout: .now() + .seconds(1))
            completedOnMain.withLock { $0 = Thread.isMainThread }
            return [FakeSpeechVoices.english]
        })
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { release.signal(); bridge.end() }
        try await until { started.withLock { $0 } }
        // This turn on the main actor must occur while enumeration is blocked.
        let heartbeat = Task { @MainActor in completedOnMain.withLock { $0 == nil } }
        #expect(await heartbeat.value)
        release.signal()
        let peer = try await connect(guest)
        _ = try await pair(peer)
        #expect(completedOnMain.withLock { $0 } == false)
    }

    @Test func voiceNoticeRefreshesTheInventoryUsedForAdmission() async throws {
        let guest = FakeSpeechGuest()
        let notifications = NotificationCenter()
        let inventory = Mutex([FakeSpeechVoices.english])
        let renderer = FakeSpeechRenderer()
        let bridge = SpeechBridge(opener: guest, renderer: renderer, center: notifications,
                                  recording: { false }, voiceList: { inventory.withLock { $0 } })
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        inventory.withLock { $0 = [FakeSpeechVoices.chinese] }
        notifications.post(name: AVSpeechSynthesizer.availableVoicesDidChangeNotification, object: nil)
        #expect(try await peer.read().body == .voices(["zh-CN"]))
        try peer.speak(generation, request: 1)
        #expect(try await peer.read().body == .refused(.noVoice))
    }

    @Test func noticeDuringVoiceRetryRefreshesAfterTheFallbackSnapshot() async throws {
        let calls = Mutex(0)
        let resume = DispatchSemaphore(value: 0)
        let voices = [FakeSpeechVoices.enhanced, FakeSpeechVoices.english]
        let inventory = SpeechVoiceInventory(enumerate: {
            let first = calls.withLock { count in
                count += 1
                return count == 1
            }
            if first { _ = resume.wait(timeout: .now() + .seconds(2)) }
            return voices
        })
        var snapshots: [[SpeechVoice]] = []
        inventory.onChange = { snapshots.append($0) }
        defer { resume.signal() }
        inventory.refresh(excluding: FakeSpeechVoices.enhanced.identifier)
        try await until { calls.withLock { $0 } == 1 }
        inventory.refresh()
        resume.signal()
        try await until { snapshots.count == 2 }
        #expect(snapshots == [[FakeSpeechVoices.english], voices])
    }

    @Test func vanishedVoiceRefreshKeepsTheFallbackForLaterRequests() async throws {
        let guest = FakeSpeechGuest()
        let renderer = FakeSpeechRenderer()
        renderer.unavailableVoiceIDs = [FakeSpeechVoices.enhanced.identifier]
        let calls = Mutex(0)
        let resume = DispatchSemaphore(value: 0)
        let clock = FakeSpeechClock()
        let bridge = SpeechBridge(opener: guest, renderer: renderer, now: { clock.now }, recording: { false }, voiceList: {
            let refresh = calls.withLock { count in
                count += 1
                return count == 2
            }
            if refresh { _ = resume.wait(timeout: .now() + .seconds(2)) }
            return [FakeSpeechVoices.enhanced, FakeSpeechVoices.english]
        })
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { resume.signal(); bridge.end() }
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        try peer.speak(generation, request: 1)
        try await until { calls.withLock { $0 } == 2 }
        try peer.send(Frame(generation: generation, request: 1, chunk: 1, body: .stop))
        resume.signal()
        #expect(try await peer.read().body == .accepted(.cold))
        #expect(renderer.selected == [FakeSpeechVoices.english])
        #expect(try await peer.read().body == .done(.stopped, sentSamples: 0))
        try peer.speak(generation, request: 2)
        #expect(try await peer.read().body == .accepted(.coldAfterStop))
        #expect(renderer.preparedVoiceIDs == [FakeSpeechVoices.enhanced.identifier,
                                              FakeSpeechVoices.english.identifier, FakeSpeechVoices.english.identifier])
        #expect(calls.withLock { $0 } == 2)
    }

    @Test func lateBufferFromClosedConnectionRetiresSlotWithoutEndingNewChunk() async throws {
        let guest = FakeSpeechGuest()
        let clock = Mutex<TimeInterval>(0)
        let voice = try installedEnglishVoice()
        var synths: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(now: { clock.withLock { $0 } }, makeSynthesizer: {
            let synth = ControlledSpeechSynthesizer()
            synths.append(synth)
            return synth
        })
        let bridge = SpeechBridge(opener: guest, renderer: renderer, now: { clock.withLock { $0 } },
                                  recording: { false }, voiceList: { [voice] })
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }

        let oldPeer = try await connect(guest)
        let oldGeneration = try await pair(oldPeer)
        try oldPeer.speak(oldGeneration, request: 1, text: "One two.")
        #expect(try await oldPeer.read().body == .accepted(.cold))
        try #require(synths.count == 1 && synths[0].writes.count == 1)
        synths[0].word(write: 0, start: 0, offset: 0)
        synths[0].word(write: 0, start: 4, offset: 44)
        try synths[0].emit(write: 0, frames: 64)
        #expect(try await oldPeer.read().body == .range(start: 0, end: 3, sample: 0))
        #expect(try await oldPeer.read().body == .range(start: 4, end: 7, sample: 22))
        guard case .pcm = try await oldPeer.read().body else { Issue.record("missing old chunk PCM"); return }
        bridge.setAskable(false)
        #expect(synths[0].stops == 1)

        bridge.setAskable(true)
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        #expect(generation > oldGeneration)
        try peer.speak(generation, request: 1)
        #expect(try await peer.read().body == .accepted(.coldAfterStop))
        try #require(synths.count == 2 && synths[1].writes.count == 1)
        try peer.send(Frame(generation: generation, request: 1, chunk: 1, body: .stop))
        #expect(try await peer.read().body == .done(.stopped, sentSamples: 0))
        try peer.speak(generation, request: 2)
        #expect(try await peer.read().body == .accepted(.coldAfterStop))
        try #require(synths.count == 2 && synths[0].writes.count == 2)

        try synths[0].emit(write: 1, frames: 64)
        guard case .pcm = try await peer.read().body else { Issue.record("missing new chunk PCM"); return }
        clock.withLock { $0 = 1.1 }
        try synths[0].emit(write: 0, frames: 64)
        try synths[0].emit(write: 1, frames: 0)
        #expect(try await peer.read().body == .done(.complete, sentSamples: 64))
        #expect(synths[0].stops == 1)
        try peer.speak(generation, request: 3)
        #expect(try await peer.read().body == .accepted(.cold))
        try #require(synths.count == 3 && synths[2].writes.count == 1)
    }

    @Test func preemptedPrewarmCannotQueueAheadOfSpeech() async throws {
        let guest = FakeSpeechGuest()
        let voice = try installedEnglishVoice()
        var synths: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(makeSynthesizer: {
            let synth = ControlledSpeechSynthesizer()
            synths.append(synth)
            return synth
        })
        let bridge = SpeechBridge(opener: guest, renderer: renderer, recording: { false }, voiceList: { [voice] })
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        try peer.send(Frame(generation: generation, body: .prewarm(["en-US"])))
        try await until { synths.first?.writes.count == 1 }
        try peer.speak(generation, request: 1)
        #expect(try await peer.read().body == .accepted(.cold))
        try #require(synths.count == 2)
        #expect(synths[0].stops == 1 && synths[0].writes.count == 1)
        #expect(synths[1].writes.count == 1)
    }

    @Test func stoppedSpeechReservesAlternationAcrossQueuedPrewarm() async throws {
        let guest = FakeSpeechGuest()
        let voice = try installedEnglishVoice()
        var synths: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(makeSynthesizer: {
            let synth = ControlledSpeechSynthesizer()
            synths.append(synth)
            return synth
        })
        let bridge = SpeechBridge(opener: guest, renderer: renderer, recording: { false }, voiceList: { [voice] })
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        try peer.speak(generation, request: 1)
        #expect(try await peer.read().body == .accepted(.cold))
        try peer.send(Frame(generation: generation, body: .prewarm(["en-US"])))
        try peer.send(Frame(generation: generation, request: 1, chunk: 0, body: .stop))
        #expect(try await peer.read().body == .done(.stopped, sentSamples: 0))
        try #require(synths.count == 1 && synths[0].writes.count == 2)
        try peer.speak(generation, request: 2)
        #expect(try await peer.read().body == .accepted(.coldAfterStop))
        try #require(synths.count == 2)
        #expect(synths[0].stops == 2)
        #expect(synths[1].writes.count == 1)
    }

    @Test func refusedVSocketOpenIncrementsFailureCount() async throws {
        let guest = FakeSpeechGuest(available: false)
        let bridge = SpeechBridge(opener: guest, renderer: FakeSpeechRenderer())
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }
        try await until { bridge.counters.counts[.connectFailed, default: 0] >= 1 }
        #expect(bridge.counters.counts[.connectFailed, default: 0] == guest.attempts)
        #expect(!bridge.connected)
    }

    private func installedEnglishVoice() throws -> SpeechVoice {
        try #require(SpeechRenderer.availableVoices().first { $0.tag == "en-US" && $0.eligible })
    }

    @Test func recordingAndMemoryWithdrawInOrder() async throws {
        let guest = FakeSpeechGuest()
        let renderer = FakeSpeechRenderer()
        let clock = FakeSpeechClock()
        let notifications = NotificationCenter()
        var recording = false
        let bridge = SpeechBridge(opener: guest, renderer: renderer, center: notifications,
                                  now: { clock.now }, recording: { recording },
                                  voiceList: { [FakeSpeechVoices.english] })
        bridge.setAskable(true)
        bridge.guestWillStart()
        defer { bridge.end() }
        let peer = try await connect(guest)
        let generation = try await pair(peer)
        // A background notification by itself is irrelevant to speech.
        notifications.post(name: UIApplication.didEnterBackgroundNotification, object: nil)
        try peer.speak(generation, request: 1)
        #expect(try await peer.read().body == .accepted(.cold))
        recording = true
        notifications.post(name: AVAudioSession.routeChangeNotification, object: nil)
        #expect(try await peer.read().body == .availability(.recording))
        #expect(try await peer.read().body == .done(.failed, sentSamples: 0))
        try peer.speak(generation, request: 2)
        #expect(try await peer.read().body == .refused(.unavailable))
        bridge.memoryWarning()
        #expect(renderer.releases == 1)
        recording = false
        notifications.post(name: AVAudioSession.routeChangeNotification, object: nil)
        #expect(try await peer.read().body == .availability(.memory))
        clock.now = 10
        bridge.refresh()
        #expect(try await peer.read().body == .availability(nil))
        try peer.speak(generation, request: 3)
        #expect(try await peer.read().body == .accepted(.cold))
        bridge.memoryWarning()
        #expect(try await peer.read().body == .availability(.memory))
        #expect(try await peer.read().body == .done(.failed, sentSamples: 0))
        #expect(renderer.releases == 2)
    }

    @Test(arguments: [false, true])
    func runtimeOffersSpeechOnlyForCapableReleaseAndFollowsRestartAndPause(offered: Bool) async throws {
        let guest = FakeSpeechGuest()
        let bridge = SpeechBridge(opener: guest, renderer: FakeSpeechRenderer(), recording: { false },
                                  voiceList: { [FakeSpeechVoices.english] })
        let system = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: system)
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: system)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 41_000_000_000)
        var configuration = Guest.fresh(on: host)
        configuration.clipboard = true
        let model = AppModel(
            guest: configuration, host: host,
            system: SystemInfo(version: "17", release: "fixture", kernel: "Linux", architecture: "arm64",
                               speech: offered ? 1 : nil, appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")))
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.speechOffered = model.system.supportsHostSpeech
        runtime.prepareFilesOverride = { _ in }
        runtime.clipboardOffered = true
        let clipboard = SyncRig()
        runtime.makeClipboard = { clipboard.adopt(receivesAndroidCopies: $0, automatic: $1, forward: $2) }
        var shellCommands: [String] = []
        runtime.runtimeShellOverride = { command, _, beforeSend in
            try beforeSend?()
            if command == SpeechDefaultWrite.command { shellCommands.append(command) }
            return ShellResult(stdout: Data("null\n".utf8), exitCode: 0)
        }
        let run = StandInRun()
        runtime.guestRunOverride = { run.enter() }
        var factories = 0
        runtime.makeSpeech = { factories += 1; return bridge }
        let view = GuestMetalView(frame: .zero, device: nil)
        // A hint of an earlier run: a run with speech takes it at its start, and one without leaves the files alone.
        InstanceFiles(directory: directory).noteSpeechUsed()
        model.start(.normal)
        runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
        do {
            try await until { run.started }
            #expect(factories == (offered ? 1 : 0))
            let instance = InstanceFiles(directory: directory)
            #expect(instance.speechUsedBefore == !offered)
            try Data().write(to: instance.speechDefault)
            await runtime.applySpeechDefault(passed: true)
            #expect(shellCommands.isEmpty)
            runtime.reached([], bootCompleted: true, recoveryStarted: false)
            await runtime.applySpeechDefault(passed: false)
            #expect(shellCommands.isEmpty)
            // A guest an earlier version made has no marker and is not asked.
            try FileManager.default.removeItem(at: instance.speechDefault)
            await runtime.applySpeechDefault(passed: true)
            #expect(shellCommands.isEmpty)
            try Data().write(to: instance.speechDefault)
            await runtime.applySpeechDefault(passed: true)
            #expect(shellCommands == (offered ? [SpeechDefaultWrite.command] : []))
            if offered {
                let first = try await pair(connect(guest))
                // The pairing wrote the hint again.
                #expect(instance.speechUsedBefore)
                runtime.guestRestarted(.began(restart: 1))
                runtime.guestRestarted(.booted(restart: 1))
                let second = try await pair(connect(guest))
                #expect(second > first)
                runtime.pause.guestDidEnd()
                #expect(!bridge.connected)
                #expect(clipboard.link.pauses.last == true)
                runtime.pause.guestDidStart()
                #expect(clipboard.link.pauses.last == false)
                let third = try await pair(connect(guest))
                #expect(third > second)
            } else {
                #expect(guest.attempts == 0)
            }
        } catch {
            run.finish()
            try? await until { !runtime.runActive }
            throw error
        }
        run.finish()
        try await until { !runtime.runActive }
        #expect(runtime.speech == nil)
    }

    /// What keeps a boot's end from sending a new guest its default speech engine.
    enum Hold: CaseIterable { case guestNotAskable, spaceAlert }

    @Test(arguments: Hold.allCases)
    func theDefaultEngineKeptAtTheBootsEndIsSentOnceAndroidCanBeAsked(hold: Hold) async throws {
        let system = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: system)
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: system)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 41_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "fixture", kernel: "Linux", architecture: "arm64",
                speech: 1, appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        // The start found room (the model's own reading is roomy). For the space alert the runtime's reading is
        // empty from the first: the watch begins with the boot, so its first reading opens the alert while Android
        // is not up, and the boot's end finds it open.
        let free = OSAllocatedUnfairLock(initialState: hold == .spaceAlert ? 0 : UInt64(41_000_000_000))
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")),
            freeSpace: { free.withLock { $0 } })
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.speechOffered = true
        runtime.speechCheckPassedOverride = false
        runtime.prepareFilesOverride = { _ in }
        var sent = 0
        runtime.runtimeShellOverride = { command, _, beforeSend in
            try beforeSend?()
            if command == SpeechDefaultWrite.command { sent += 1 }
            return ShellResult(stdout: Data(), exitCode: 0)
        }
        let run = StandInRun()
        runtime.guestRunOverride = { run.enter() }
        runtime.makeSpeech = {
            SpeechBridge(
                opener: FakeSpeechGuest(), renderer: FakeSpeechRenderer(), recording: { false },
                voiceList: { [FakeSpeechVoices.english] })
        }
        let view = GuestMetalView(frame: .zero, device: nil)
        model.start(.normal)
        runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
        do {
            try await until { run.started }
            let instance = InstanceFiles(directory: directory)
            try Data().write(to: instance.speechDefault)
            switch hold {
            case .guestNotAskable:
                runtime.speechCheckPassedOverride = true
                runtime.pause.guestDidEnd()
                runtime.reached([], bootCompleted: true, recoveryStarted: false)
                try await Task.sleep(for: .milliseconds(200))
                #expect(sent == 0 && instance.speechDefaultPending)
                runtime.pause.guestDidStart()
            case .spaceAlert:
                try await until { model.spacePause.map { $0.stage != .pausing } == true }
                runtime.reached([], bootCompleted: true, recoveryStarted: false)
                // Speech passes while the alert holds the guest: nothing is sent to it.
                runtime.speechCheckPassedOverride = true
                await runtime.applySpeechDefault(passed: true)
                #expect(sent == 0 && instance.speechDefaultPending)
                free.withLock { $0 = 41_000_000_000 }
                if model.spacePause?.stage == .paused {
                    #expect(await runtime.resumeAfterSpacePause())
                } else {
                    #expect(await runtime.checkSpaceAfterPauseFailed())
                }
            }
            try await until { sent > 0 }
            #expect(sent == 1 && !instance.speechDefaultPending)
        } catch {
            run.finish()
            try? await until { !runtime.runActive }
            throw error
        }
        run.finish()
        try await until { !runtime.runActive }
    }

    /// A run whose virtual machine is owed its default engine, on a run clock the test moves. Its speech default
    /// command goes over adb to `guest`.
    private struct Owed {
        let runtime: LiveRuntime
        let model: AppModel
        let instance: InstanceFiles
        let free: OSAllocatedUnfairLock<UInt64>
        let elapsed: OSAllocatedUnfairLock<Duration>
        let guest: GatedAdbd

        var sent: [String] { guest.adbd.shellCommands }

        /// Android completes its boot, and what it starts of the write ends.
        @MainActor func boot() async {
            runtime.reached([], bootCompleted: true, recoveryStarted: false)
            await runtime.speechDefaultWriteUnderWay?.value
        }

        /// The guest is woken, which tries the write again.
        @MainActor func wake() {
            runtime.pause.guestDidEnd()
            runtime.pause.guestDidStart()
        }
    }

    private func withOwedRun(
        freeAtStart: UInt64 = 41_000_000_000, _ body: @MainActor (Owed) async throws -> Void
    ) async throws {
        let system = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: system)
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: system)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 41_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "fixture", kernel: "Linux", architecture: "arm64",
                speech: 1, appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        let free = OSAllocatedUnfairLock(initialState: freeAtStart)
        let elapsed = OSAllocatedUnfairLock(initialState: Duration.zero)
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")),
            freeSpace: { free.withLock { $0 } }, runClock: GuestRunClock(source: { elapsed.withLock { $0 } }))
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.speechOffered = true
        runtime.speechCheckPassedOverride = true
        runtime.prepareFilesOverride = { _ in }
        let guest = GatedAdbd()
        defer { guest.shutdown() }
        let operations = AdbGuestOperations(
            identity: try throwawayIdentity(), clock: runtime.clock, device: "iPhone", connector: guest,
            hostFree: { .max }, run: GuestRunMark.random())
        runtime.runtimeShellOverride = { command, limit, beforeSend in
            guard command == SpeechDefaultWrite.command else { return ShellResult(stdout: Data(), exitCode: 0) }
            return try await operations.shell(command, limit: limit, beforeSend: beforeSend)
        }
        let run = StandInRun()
        runtime.guestRunOverride = { run.enter() }
        runtime.makeSpeech = {
            SpeechBridge(
                opener: FakeSpeechGuest(), renderer: FakeSpeechRenderer(), recording: { false },
                voiceList: { [FakeSpeechVoices.english] })
        }
        let view = GuestMetalView(frame: .zero, device: nil)
        model.start(.normal)
        runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
        do {
            try await until { run.started }
            let instance = InstanceFiles(directory: directory)
            try Data().write(to: instance.speechDefault)
            try await body(
                Owed(runtime: runtime, model: model, instance: instance, free: free, elapsed: elapsed, guest: guest))
        } catch {
            run.finish()
            try? await until { !runtime.runActive }
            throw error
        }
        run.finish()
        try await until { !runtime.runActive }
    }

    @Test(arguments: [(100, true), (121, false), (3600, false)])
    func theDefaultEngineNotReachedAtTheBootsEndIsSentOnlySoonAfter(seconds: Int, sends: Bool) async throws {
        try await withOwedRun { rig in
            rig.guest.failsToConnect = true
            await rig.boot()
            #expect(rig.sent.isEmpty && rig.instance.speechDefaultPending)
            rig.guest.failsToConnect = false
            rig.elapsed.withLock { $0 = .seconds(seconds) }
            rig.wake()
            await rig.runtime.speechDefaultWriteUnderWay?.value
            // Android's framework restarting completes once more, in the same boot.
            await rig.boot()
            #expect(rig.sent == (sends ? [SpeechDefaultWrite.command] : []))
            #expect(rig.instance.speechDefaultPending == !sends)
            guard !sends else { return }
            #expect(rig.guest.adbd.connectionCount == 0)
            // The next boot takes it up.
            rig.runtime.guestRestarted(.began(restart: 1))
            rig.runtime.guestRestarted(.booted(restart: 1))
            await rig.boot()
            #expect(rig.sent == [SpeechDefaultWrite.command] && !rig.instance.speechDefaultPending)
        }
    }

    @Test func theDefaultEngineIsNotSentWhereItsTimeRunsOutWhileConnecting() async throws {
        try await withOwedRun { rig in
            rig.guest.failsToConnect = true
            await rig.boot()
            rig.guest.failsToConnect = false
            rig.guest.holdNext()
            rig.elapsed.withLock { $0 = .seconds(115) }
            rig.wake()
            let attempt = try #require(rig.runtime.speechDefaultWriteUnderWay)
            try await until { rig.guest.isHeld }
            rig.elapsed.withLock { $0 = .seconds(121) }
            rig.guest.release()
            await attempt.value
            #expect(rig.sent.isEmpty && rig.instance.speechDefaultPending)
        }
    }

    @Test func aSpaceHoldWhileTheDefaultEngineConnectsLeavesItOwed() async throws {
        // The space watch begins with the boot, and its next reading comes after a time that the last one sets:
        // 2 s, the shortest, where the space is just above the line the watch pauses below.
        let nearlyFull = RunSpace.pauseBelowBytes + 100 * Bytes.mib
        try await withOwedRun(freeAtStart: nearlyFull) { rig in
            // A reading of the watch leaves its figure in the model: wait for one, so that the next follows in 2 s.
            rig.model.host.freeStorageBytes = 1
            try await until { rig.model.host.freeStorageBytes == nearlyFull }
            rig.guest.holdNext()
            rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
            let attempt = try #require(rig.runtime.speechDefaultWriteUnderWay)
            try await until { rig.guest.isHeld }
            // The disk fills while the command connects, and the watch finds it at its next reading.
            rig.free.withLock { $0 = 0 }
            try await until { rig.model.spacePause.map { $0.stage != .pausing } == true }
            rig.guest.release()
            await attempt.value
            #expect(rig.sent.isEmpty && rig.instance.speechDefaultPending)
            rig.free.withLock { $0 = 41_000_000_000 }
            if rig.model.spacePause?.stage == .paused {
                #expect(await rig.runtime.resumeAfterSpacePause())
            } else {
                #expect(await rig.runtime.checkSpaceAfterPauseFailed())
            }
            try await until { !rig.sent.isEmpty }
            #expect(rig.sent == [SpeechDefaultWrite.command] && !rig.instance.speechDefaultPending)
        }
    }

    @Test func aRestartWhileTheDefaultEngineConnectsLeavesItOwed() async throws {
        try await withOwedRun { rig in
            rig.guest.holdNext()
            rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
            let attempt = try #require(rig.runtime.speechDefaultWriteUnderWay)
            try await until { rig.guest.isHeld }
            rig.runtime.guestRestarted(.began(restart: 1))
            rig.guest.release()
            await attempt.value
            #expect(rig.sent.isEmpty && rig.instance.speechDefaultPending)
            rig.runtime.guestRestarted(.booted(restart: 1))
            await rig.boot()
            #expect(rig.sent == [SpeechDefaultWrite.command] && !rig.instance.speechDefaultPending)
        }
    }

    private func connect(_ guest: FakeSpeechGuest) async throws -> Peer {
        var fd: Int32?
        try await until {
            if fd == nil { fd = guest.takePeer() }
            return fd != nil
        }
        return Peer(try #require(fd))
    }

    private func pair(_ peer: Peer) async throws -> UInt32 {
        try peer.send(Frame(generation: 0, body: .helloGuest(major: 1, minor: 0, window: 32768)))
        let hello = try await peer.read()
        #expect(hello.body == .helloHost(major: 1, minor: 0))
        let voices = try await peer.read()
        guard case .voices = voices.body else { Issue.record("missing voice announcement"); throw CancellationError() }
        #expect(try await peer.read().body == .availability(nil))
        return hello.generation
    }

    private func until(_ condition: () -> Bool) async throws {
        let deadline = ContinuousClock.now + .seconds(5)
        while !condition(), ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        try #require(condition())
    }

    private nonisolated final class StandInRun: Sendable {
        private let entered = Mutex(false)
        private let done = DispatchSemaphore(value: 0)
        var started: Bool { entered.withLock { $0 } }

        func enter() -> Int32 {
            entered.withLock { $0 = true }
            return done.wait(timeout: .now() + .seconds(30)) == .success ? 0 : -1
        }

        func finish() { done.signal() }
    }

    @MainActor
    private final class Peer {
        private let descriptor: Int32
        private var pending = Data()

        private var open = true

        init(_ descriptor: Int32) { self.descriptor = descriptor }
        deinit { if open { Darwin.close(descriptor) } }

        /// The guest's end of the connection ends, as when Android stops the service that holds it.
        func close() {
            guard open else { return }
            open = false
            Darwin.close(descriptor)
        }

        func speak(_ generation: UInt32, request: UInt32, text: String = "Synthetic.") throws {
            try send(Frame(generation: generation, request: request, chunk: 1,
                           body: .speak(.init(rate: 100, pitch: 100, tag: "en-US", text: text))))
        }

        func send(_ frame: Frame) throws {
            let bytes = try frame.encoded(direction: .toHost)
            let count = bytes.withUnsafeBytes { Darwin.send(descriptor, $0.baseAddress, $0.count, MSG_DONTWAIT) }
            try #require(count == bytes.count)
        }

        func read() async throws -> Frame {
            let deadline = ContinuousClock.now + .seconds(2)
            while ContinuousClock.now < deadline {
                if pending.count >= Wire.headerSize {
                    let count = try Wire.frameSize(pending)
                    if pending.count >= count {
                        let result = try Wire.decode(pending.prefix(count), direction: .toGuest)
                        pending.removeFirst(count)
                        return result
                    }
                }
                var buffer = [UInt8](repeating: 0, count: 4096)
                let count = recv(descriptor, &buffer, buffer.count, MSG_DONTWAIT)
                if count > 0 { pending.append(contentsOf: buffer.prefix(count)) }
                else if count == 0 { throw POSIXError(.EPIPE) }
                else if errno == EAGAIN || errno == EINTR { try await Task.sleep(for: .milliseconds(5)) }
                else { throw POSIXError(.EIO) }
            }
            throw POSIXError(.ETIMEDOUT)
        }
    }
}
