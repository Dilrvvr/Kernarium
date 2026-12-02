// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import MediaPlayer
import Testing
import UIKit
@testable import Andarium

/// The Now Playing card and the remote commands, through the seams the
/// system's own centers sit behind: what is written, when, and what the
/// handler receives.
@MainActor
private final class FakeInfo: NowPlayingInfoSink {
    private(set) var writes = 0
    var info: [String: Any]? {
        didSet { writes += 1 }
    }
    var state: MPNowPlayingPlaybackState = .unknown
}

@MainActor
private final class FakeSurface: RemoteCommandSurface {
    private(set) var enabled: RemoteCommands = []
    private(set) var card: RemoteCardBinding?
    var handler: (@MainActor (RemoteCommand, RemoteCardBinding?) -> Void)?
    func enable(_ commands: RemoteCommands) { enabled = commands }
    func deliver(to handler: @escaping @MainActor (RemoteCommand, RemoteCardBinding?) -> Void) { self.handler = handler }
    func showsCard(_ card: RemoteCardBinding?) { self.card = card }

    /// What the system does: the card is read when the command is delivered,
    /// and the main queue takes the command later (the returned step).
    func deliverNow(_ command: RemoteCommand) -> @MainActor () -> Void {
        let card = card
        return { [handler] in handler?(command, card) }
    }
}

@MainActor
private final class FakeHandle: PauseTimerHandle {
    var cancelled = false
    func cancel() { cancelled = true }
}

/// Timers that run when the test moves time.
@MainActor
private final class FakeTimers: PauseTimers {
    private var entries: [(due: Double, action: @MainActor () -> Void, handle: FakeHandle)] = []
    var now = 100.0

    func schedule(after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void) -> any PauseTimerHandle {
        let handle = FakeHandle()
        entries.append((now + seconds, action, handle))
        return handle
    }

    func keepScheduled(named name: String) -> any PauseTimerHandle { FakeHandle() }

    var pending: Int { entries.filter { !$0.handle.cancelled }.count }

    func advance(by seconds: Double) {
        let target = now + seconds
        while let next = entries.filter({ !$0.handle.cancelled && $0.due <= target }).min(by: { $0.due < $1.due }) {
            now = max(now, next.due)
            entries.removeAll { $0.handle === next.handle }
            next.action()
        }
        now = target
    }
}

/// The cache's lookups, counted and observed from whatever thread they run on.
private final class LookupLog: @unchecked Sendable {
    private let lock = NSLock()
    private var lookups: [String] = []
    private var threads: [Bool] = []
    func note(_ package: String) {
        lock.withLock {
            lookups.append(package)
            threads.append(Thread.isMainThread)
        }
    }
    var count: Int { lock.withLock { lookups.count } }
    var ranOnMain: Bool { lock.withLock { threads.contains(true) } }
}

@MainActor
private final class FakeApps: MediaAppLookup {
    var labels: [String: String] = [:]
    var icons: [String: Data] = [:]
    let log = LookupLog()
    /// A lookup that waits for the test: the catalog's lock held by a refresh.
    var gate: DispatchSemaphore?

    func resolver() -> @Sendable (String) -> MediaAppInfo {
        let labels = labels
        let icons = icons
        let log = log
        let gate = gate
        return { package in
            _ = gate?.wait(timeout: .now() + 2)
            log.note(package)
            return MediaAppInfo(label: labels[package], iconData: icons[package])
        }
    }
}

@MainActor
private final class FakeAlbumArt: AlbumArtLookup {
    var images: [UInt32: UIImage] = [:]
    private(set) var lookups: [UInt32] = []
    func albumArt(id: UInt32) -> UIImage? {
        lookups.append(id)
        return images[id]
    }
}

@MainActor
private struct Rig {
    let info = FakeInfo()
    let surface = FakeSurface()
    let apps = FakeApps()
    let center: NowPlayingCenter
    let received = Received()
    let timers = FakeTimers()

    @MainActor
    final class Received {
        var commands: [RemoteCommand] = []
        var cards: [RemoteCardBinding?] = []
    }

    init(clock: @escaping @MainActor () -> Double = { MonotonicClock.continuousSeconds() }) {
        let received = received
        center = NowPlayingCenter(
            sink: info, surface: surface, apps: apps, timers: timers, clock: clock,
            handler: { command, card in
                received.commands.append(command)
                received.cards.append(card)
            })
    }

    static let package = "com.example.music"

    static func session(
        title: String = "Tone", state: Int = AndroidPlayback.playing, positionMs: Int64 = 1_000,
        actions: MediaActions = [.play, .pause, .skipToNext, .skipToPrevious]
    ) -> MediaSession {
        MediaSession(
            package: package, state: state, positionMs: positionMs, speed: 1, updatedMs: 0, actions: actions,
            usage: 1, playbackType: MediaSession.localPlayback, title: title, artist: "Probe", album: "Album",
            durationMs: -1, artworkID: nil, source: .dump)
    }

    /// The card for `session` as the policy decides it, with sound reaching
    /// the output.
    static func plan(_ session: MediaSession, now: Double = 100, label: String? = nil) -> NowPlayingPlan? {
        var state = MediaState()
        state.update(session: session, uptimeMs: nil, at: now)
        state.apply(.outputStarted, at: now)
        return NowPlayingPlan.make(state: state, mode: .media, now: now, appLabel: label)
    }
}

@MainActor
struct NowPlayingCenterTests {
    @Test func aPlayingSessionShowsItsCardAndOnlyTheCommandsItOffers() throws {
        let rig = Rig()
        // Before any card, no control is drawn.
        #expect(rig.surface.enabled == [])
        rig.center.show(Rig.plan(Rig.session()), now: 100, run: 1)
        let info = try #require(rig.info.info)
        #expect(info[MPMediaItemPropertyTitle] as? String == "Tone")
        #expect(info[MPMediaItemPropertyArtist] as? String == "Probe")
        #expect(info[MPMediaItemPropertyAlbumTitle] as? String == "Album")
        #expect(info[MPNowPlayingInfoPropertyElapsedPlaybackTime] as? Double == 1)
        #expect(info[MPNowPlayingInfoPropertyPlaybackRate] as? Double == 1)
        #expect(info[MPNowPlayingInfoPropertyMediaType] as? UInt == MPNowPlayingInfoMediaType.audio.rawValue)
        #expect(rig.info.state == .playing)
        #expect(rig.surface.enabled == [.play, .pause, .togglePlayPause, .nextTrack, .previousTrack])
    }

    @Test func aPausedSessionShowsPausedWithARateOfZero() throws {
        let rig = Rig()
        // It played, and the person paused it: its card stays, paused.
        var state = MediaState()
        state.update(session: Rig.session(), uptimeMs: nil, at: 100)
        state.apply(.outputStarted, at: 100)
        state.update(session: Rig.session(state: AndroidPlayback.paused), uptimeMs: nil, at: 105)
        state.apply(.outputStopped, at: 105)
        let plan = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 106))
        #expect(plan.playback == .paused)
        rig.center.show(plan, now: 106, run: 1)
        #expect(rig.info.state == .paused)
        #expect(rig.info.info?[MPNowPlayingInfoPropertyPlaybackRate] as? Double == 0)
    }

    @Test func noPlanTakesTheCardAndEveryCommandAway() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session()), now: 100, run: 1)
        rig.center.show(nil, now: 101, run: 1)
        #expect(rig.info.info == nil)
        #expect(rig.info.state == .stopped)
        #expect(rig.surface.enabled == [])
        #expect(rig.center.current == nil)
    }

    @Test func clearTakesAnythingAwayAndTheNextPlanIsShownAgain() {
        let rig = Rig()
        let plan = Rig.plan(Rig.session())
        rig.center.show(plan, now: 100, run: 1)
        rig.center.clear()
        #expect(rig.info.info == nil)
        #expect(rig.surface.enabled == [])
        rig.center.show(plan, now: 100, run: 1)
        #expect(rig.info.info != nil)
        #expect(rig.center.current == plan)
    }

    @Test func theCardIsWrittenOnlyWhenSomethingOtherThanTimeChanged() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session(), now: 100), now: 100, run: 1)
        let first = rig.info.writes
        // Ten seconds later at the extrapolated position: iOS runs the clock.
        rig.center.show(Rig.plan(Rig.session(positionMs: 11_000), now: 110), now: 110, run: 1)
        #expect(rig.info.writes == first)
        // A seek is a change.
        rig.center.show(Rig.plan(Rig.session(positionMs: 61_000), now: 120), now: 120, run: 1)
        #expect(rig.info.writes == first + 1)
        // So is a new title.
        rig.center.show(Rig.plan(Rig.session(title: "Next", positionMs: 71_000), now: 130), now: 130, run: 1)
        #expect(rig.info.writes == first + 2)
    }

    @Test func aCommandFromIOSReachesTheHandler() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session()), now: 100, run: 1)
        rig.surface.handler?(.nextTrack, nil)
        rig.surface.handler?(.skipForward(seconds: 15), nil)
        #expect(rig.received.commands == [.nextTrack, .skipForward(seconds: 15)])
    }

    private func until(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(5)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(5))
        }
        return condition()
    }

    private static var iconData: Data { UIImage(systemName: "music.note")!.pngData()! }

    @Test func anEmptyTitleIsStoodForByTheLabelOfTheAndroidApp() async {
        let rig = Rig()
        rig.apps.labels[Rig.package] = "Example Music"
        // The first ask starts the lookup; the label is there once it lands.
        #expect(rig.center.appLabel(for: Rig.package) == nil)
        #expect(await until { rig.center.appLabel(for: Rig.package) == "Example Music" })
        let label = rig.center.appLabel(for: Rig.package)
        #expect(rig.center.appLabel(for: nil) == nil)
        #expect(rig.center.appLabel(for: "com.example.unknown") == nil)
        rig.center.show(Rig.plan(Rig.session(title: ""), label: label), now: 100, run: 1)
        #expect(rig.info.info?[MPMediaItemPropertyTitle] as? String == "Example Music")
    }

    @Test func theArtworkIsTheIconOfTheAndroidAppLookedUpOncePerPackage() async throws {
        let rig = Rig()
        rig.apps.icons[Rig.package] = Self.iconData
        // The card is given again when the lookup lands, with the picture.
        let center = rig.center
        center.refresh = { center.show(Rig.plan(Rig.session(title: "One")), now: 102, run: 1) }
        center.show(Rig.plan(Rig.session(title: "One")), now: 100, run: 1)
        #expect(rig.info.info?[MPMediaItemPropertyArtwork] == nil)
        #expect(await until { rig.info.info?[MPMediaItemPropertyArtwork] is MPMediaItemArtwork })
        center.refresh = nil
        rig.center.show(Rig.plan(Rig.session(title: "Two")), now: 104, run: 1)
        #expect(rig.info.info?[MPMediaItemPropertyArtwork] is MPMediaItemArtwork)
        #expect(rig.apps.log.count == 1)
    }

    @Test func aLookupNeverRunsOnTheMainActorAndTheCardNeverWaitsOnIt() async {
        let rig = Rig()
        rig.apps.labels[Rig.package] = "Example Music"
        // The cache's lock is held by a refresh of the catalog.
        let gate = DispatchSemaphore(value: 0)
        rig.apps.gate = gate
        let began = ContinuousClock.now
        _ = rig.center.appLabel(for: Rig.package)
        rig.center.show(Rig.plan(Rig.session(title: "One")), now: 100, run: 1)
        #expect(ContinuousClock.now - began < .milliseconds(500))
        #expect(rig.info.info?[MPMediaItemPropertyTitle] as? String == "One")
        gate.signal()
        #expect(await until { rig.apps.log.count == 1 })
        #expect(!rig.apps.log.ranOnMain)
    }

    @Test func aPackageNothingWasFoundForIsLookedUpAgainLater() async {
        var now = 100.0
        let rig = Rig(clock: { now })
        _ = rig.center.appLabel(for: Rig.package)
        #expect(await until { rig.apps.log.count == 1 })
        // Asked again at once, it is not looked up again.
        _ = rig.center.appLabel(for: Rig.package)
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.apps.log.count == 1)
        // The catalog is listed later: the next ask after the delay finds it.
        rig.apps.labels[Rig.package] = "Example Music"
        now += NowPlayingCenter.retryAfter + 1
        _ = rig.center.appLabel(for: Rig.package)
        #expect(await until { rig.center.appLabel(for: Rig.package) == "Example Music" })
    }

    @Test func theAlbumArtTheToolSentIsTheCardsPictureAndTheIconStandsInWhereItIsGone() async throws {
        let rig = Rig()
        let albumArt = FakeAlbumArt()
        let picture = try #require(UIImage(systemName: "photo"))
        albumArt.images[7] = picture
        rig.center.albumArt = albumArt
        rig.apps.icons[Rig.package] = Self.iconData
        var session = Rig.session(title: "One")
        session.artworkID = 7
        session.source = .bridge
        rig.center.show(Rig.plan(session), now: 100, run: 1)
        #expect(albumArt.lookups == [7])
        // The icon is not looked up for a card that has its picture.
        #expect(rig.apps.log.count == 0)
        let artwork = rig.info.info?[MPMediaItemPropertyArtwork] as? MPMediaItemArtwork
        #expect(artwork?.bounds.size == picture.size)
        // The picture is no longer held (the stream ended): the app's icon, once it is looked up.
        albumArt.images[7] = nil
        let center = rig.center
        session.title = "Two"
        center.refresh = { center.show(Rig.plan(session), now: 103, run: 1) }
        center.show(Rig.plan(session), now: 101, run: 1)
        #expect(await until { rig.apps.log.count == 1 })
        #expect(await until { rig.info.info?[MPMediaItemPropertyArtwork] is MPMediaItemArtwork })
        center.refresh = nil
        // Without a bridge at all, an id names nothing.
        rig.center.albumArt = nil
        let before = albumArt.lookups.count
        session.title = "Three"
        rig.center.show(Rig.plan(session), now: 110, run: 1)
        #expect(albumArt.lookups.count == before)
    }

    @Test func anAppWithoutAnIconGivesNoArtworkAndiOSDrawsItsOwn() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session()), now: 100, run: 1)
        #expect(rig.info.info?[MPMediaItemPropertyArtwork] == nil)
    }

    // MARK: A command is for the card it was given for

    @Test func aCommandCarriesTheCardThatStoodWhenTheSystemDeliveredIt() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session()), now: 100, run: 3)
        let taken = rig.surface.deliverNow(.pause)
        // Another session becomes the card before the main queue takes it.
        var other = Rig.session(title: "Other")
        other.package = "com.example.other"
        rig.center.show(Rig.plan(other, now: 101), now: 101, run: 3)
        taken()
        #expect(rig.received.commands == [.pause])
        #expect(rig.received.cards == [RemoteCardBinding(package: Rig.package, run: 3)])
        #expect(rig.surface.card == RemoteCardBinding(package: "com.example.other", run: 3))
    }

    @Test func noCardIsNoBindingAndClearTakesTheBindingAway() {
        let rig = Rig()
        #expect(rig.surface.card == nil)
        rig.center.show(Rig.plan(Rig.session()), now: 100, run: 1)
        #expect(rig.surface.card == RemoteCardBinding(package: Rig.package, run: 1))
        rig.center.show(nil, now: 101, run: 1)
        #expect(rig.surface.card == nil)
        rig.center.show(Rig.plan(Rig.session()), now: 102, run: 1)
        rig.center.clear()
        #expect(rig.surface.card == nil)
    }

    @Test func theBindingFollowsTheGuestRunWhenTheCardIsTheSame() {
        let rig = Rig()
        let plan = Rig.plan(Rig.session())
        rig.center.show(plan, now: 100, run: 3)
        rig.center.show(plan, now: 100, run: 4)
        #expect(rig.surface.card == RemoteCardBinding(package: Rig.package, run: 4))
    }

    // MARK: Writes to iOS are rate-limited, and the last state wins

    @Test func eightChangesAtOneInstantAreOneWriteAndTheLastStateAfterTheInterval() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session(title: "One")), now: 100, run: 1)
        let first = rig.info.writes
        for index in 2...9 {
            rig.center.show(Rig.plan(Rig.session(title: "Title \(index)")), now: 100, run: 1)
        }
        #expect(rig.info.writes == first)
        #expect(rig.info.info?[MPMediaItemPropertyTitle] as? String == "One")
        #expect(rig.timers.pending == 1)
        // When the interval is up the owner decides the plan again: what is
        // true then is what is shown.
        rig.center.refresh = { [center = rig.center] in
            center.show(Rig.plan(Rig.session(title: "Title 9")), now: 101.01, run: 1)
        }
        rig.timers.advance(by: 1.1)
        #expect(rig.info.writes == first + 1)
        #expect(rig.info.info?[MPMediaItemPropertyTitle] as? String == "Title 9")
    }

    @Test func aChangeAfterTheIntervalIsWrittenAtOnce() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session(title: "One")), now: 100, run: 1)
        let first = rig.info.writes
        rig.center.show(Rig.plan(Rig.session(title: "Two")), now: 101.2, run: 1)
        #expect(rig.info.writes == first + 1)
        #expect(rig.timers.pending == 0)
    }

    @Test func aChangeBetweenPlayingAndPausedWaitsAQuarterSecondAtMostNotTheInterval() {
        let rig = Rig()
        let playing = Rig.plan(Rig.session())
        rig.center.show(playing, now: 100, run: 1)
        let first = rig.info.writes
        // The paused card, from a session that played.
        var state = MediaState()
        state.update(session: Rig.session(), uptimeMs: nil, at: 100)
        state.apply(.outputStarted, at: 100)
        state.update(session: Rig.session(state: AndroidPlayback.paused), uptimeMs: nil, at: 100.1)
        let paused = NowPlayingPlan.make(state: state, mode: .media, now: 100.1)
        #expect(paused?.playback == .paused)
        // Inside the quarter second the change waits for it, not for the second.
        rig.center.show(paused, now: 100.1, run: 1)
        #expect(rig.info.writes == first && rig.timers.pending == 1)
        rig.center.refresh = { [center = rig.center] in center.show(paused, now: 100.37, run: 1) }
        rig.timers.advance(by: 0.3)
        #expect(rig.info.writes == first + 1)
        #expect(rig.info.state == .paused)
        // Past the quarter second it is written at once, and any other change
        // inside the second still waits.
        rig.center.show(playing, now: 100.7, run: 1)
        #expect(rig.info.writes == first + 2 && rig.info.state == .playing)
        rig.center.show(Rig.plan(Rig.session(title: "Other")), now: 100.8, run: 1)
        #expect(rig.info.writes == first + 2 && rig.timers.pending == 1)
    }

    @Test func aChangeThatSettlesBackToWhatIsShownWritesNothing() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session(title: "One")), now: 100, run: 1)
        let first = rig.info.writes
        rig.center.show(Rig.plan(Rig.session(title: "Two")), now: 100.2, run: 1)
        rig.center.refresh = { [center = rig.center] in
            center.show(Rig.plan(Rig.session(title: "One")), now: 101.01, run: 1)
        }
        rig.timers.advance(by: 1.1)
        #expect(rig.info.writes == first)
    }

    // MARK: A deferred clear leaves the card of its own run

    @Test func aCardThatWaitsToBeTakenAwayKeepsTheRunItWasShownFor() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session()), now: 100, run: 1)
        // The guest restarts: the new run has no session, and the interval has
        // not passed, so the old card stays on the display.
        rig.center.show(nil, now: 100.2, run: 2)
        #expect(rig.info.info != nil)
        #expect(rig.surface.card == RemoteCardBinding(package: Rig.package, run: 1))
        let taken = rig.surface.deliverNow(.pause)
        taken()
        #expect(rig.received.cards == [RemoteCardBinding(package: Rig.package, run: 1)])
    }

    @Test func anotherAppsPlanThatWaitsLeavesTheDisplayedCardsRun() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session()), now: 100, run: 1)
        var other = Rig.session(title: "Other")
        other.package = "com.example.other"
        rig.center.show(Rig.plan(other, now: 100.2), now: 100.2, run: 2)
        #expect(rig.surface.card == RemoteCardBinding(package: Rig.package, run: 1))
    }

    // MARK: A lookup inside the interval does not keep a card the plan took away

    @Test func aLookupThatLandsWhileTheCardWaitsToGoDoesNotKeepTheCard() async {
        var now = 100.0
        let rig = Rig(clock: { now })
        rig.apps.labels[Rig.package] = "Example Music"
        let gate = DispatchSemaphore(value: 0)
        rig.apps.gate = gate
        let center = rig.center
        center.show(Rig.plan(Rig.session()), now: 100, run: 1)
        #expect(rig.info.info != nil)
        // The session goes inside the interval; the lookup finishes before the
        // clear is written.
        now = 100.5
        center.show(nil, now: 100.5, run: 1)
        #expect(rig.info.info != nil)
        center.refresh = { center.show(nil, now: now, run: 1) }
        gate.signal()
        #expect(await until { rig.apps.log.count == 1 })
        // The lookup lands on the main actor; the interval ends.
        try? await Task.sleep(for: .milliseconds(100))
        now = 101.6
        rig.timers.advance(by: 2)
        center.show(nil, now: now, run: 1)
        #expect(rig.info.info == nil, "the old card stayed on the display")
        #expect(rig.info.state == .stopped)
    }

    // MARK: A lookup belongs to its run, and the cache is small

    @Test func aLookupThatLandsAfterTheRunEndedFillsNothingOfTheNext() async {
        let rig = Rig()
        rig.apps.labels[Rig.package] = "Old Label"
        let gate = DispatchSemaphore(value: 0)
        rig.apps.gate = gate
        _ = rig.center.appLabel(for: Rig.package)
        // The run ends while the lookup is out; the next run asks afresh and
        // gets what the cache says now.
        rig.center.clear()
        rig.apps.labels[Rig.package] = "New Label"
        rig.apps.gate = nil
        _ = rig.center.appLabel(for: Rig.package)
        #expect(await until { rig.center.appLabel(for: Rig.package) == "New Label" })
        gate.signal()
        try? await Task.sleep(for: .milliseconds(150))
        #expect(rig.center.appLabel(for: Rig.package) == "New Label")
    }

    @Test func theCacheKeepsAFewPackagesAndTheRunsEndEmptiesIt() async {
        let rig = Rig()
        let count = NowPlayingCenter.cacheLimit * 3
        for index in 0..<count {
            _ = rig.center.appLabel(for: "com.example.guest\(index)")
        }
        #expect(await until { rig.apps.log.count == count })
        try? await Task.sleep(for: .milliseconds(100))
        #expect(rig.center.cachedPackageCount <= NowPlayingCenter.cacheLimit)
        #expect(rig.center.cachedPackageCount > 0)
        rig.center.clear()
        #expect(rig.center.cachedPackageCount == 0)
    }

    @Test func clearCancelsAChangeThatWaits() {
        let rig = Rig()
        rig.center.show(Rig.plan(Rig.session(title: "One")), now: 100, run: 1)
        rig.center.show(Rig.plan(Rig.session(title: "Two")), now: 100.2, run: 1)
        #expect(rig.timers.pending == 1)
        rig.center.clear()
        #expect(rig.timers.pending == 0)
    }
}
