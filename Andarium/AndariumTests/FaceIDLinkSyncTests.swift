// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit

@testable import Andarium

/// The model's end of Android's fingerprint sensor (`FaceIDLinkSync`: the control, what a person sees and
/// what Android is told), over a fake connection, a fake device check and a scripted guest. The machine and
/// its run are tested in AndariumCore.
private final class SensorLink: BiometricSensorLink, @unchecked Sendable {
    private(set) var opens = 0
    private(set) var closes = 0
    private(set) var sent: [BiometricFrame] = []

    func open() { opens += 1 }
    func close() { closes += 1 }
    func send(_ frame: BiometricFrame) { sent.append(frame) }
    func setPaused(_ paused: Bool) {}

    /// The answers (RESULT frames) sent so far.
    var results: [BiometricFrame] { sent.filter { $0.kind == .result } }
    var lastOutcome: BiometricFrame.Outcome? { results.last?.payload.first.flatMap(BiometricFrame.Outcome.init) }
}

@MainActor
private final class Domain: BiometricDomainReading {
    var state = BiometricDomain.hash([1, 2, 3, 4])
    func read() -> BiometricDomain { state }
}

/// The device's own check, which answers what a test says and tells when it was asked.
@MainActor
private final class Asker: BiometricDeviceAsking {
    private(set) var asked = 0
    private(set) var abandoned = 0
    var answers: [BiometricDeviceResult] = []
    /// A check that does not answer until the test says.
    var held = false
    private var waiting: CheckedContinuation<BiometricDeviceResult, Never>?

    func ask(reason: String) async -> BiometricDeviceResult {
        asked += 1
        if held { return await withCheckedContinuation { waiting = $0 } }
        return answers.isEmpty ? .matched : answers.removeFirst()
    }

    func answer(_ result: BiometricDeviceResult) {
        waiting?.resume(returning: result)
        waiting = nil
    }

    func abandon() {
        abandoned += 1
        answer(.cancelled)
    }
}

private final class Secrets: PairingSecretStore, @unchecked Sendable {
    private let lock = NSLock()
    private var secret: [UInt8]?
    /// Reads fail, as a Keychain does before its first unlock, while the secret is still there.
    var unreadable: Bool {
        get { lock.withLock { failing } }
        set { lock.withLock { failing = newValue } }
    }
    private var failing = false
    func read() -> PairingSecretRead {
        lock.withLock { failing ? .unreadable : secret.map { .present($0) } ?? .absent }
    }
    func createIfAbsent() -> PairingSecretRead {
        lock.withLock {
            if secret == nil { secret = (0..<BiometricProtocol.secretSize).map { UInt8($0 &* 7 &+ 1) } }
            return .present(secret!)
        }
    }
}

/// The machine's clock, which a test may put forward.
@MainActor
private final class Clock {
    var ahead: Int64 = 0
}

/// The window and scene of the guest's view: whether a person can act in them now.
@MainActor
private final class Seat {
    var acts = true
}

@MainActor
private final class Rig {
    let seat = Seat()
    let clock = Clock()
    let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    let model: AppModel
    let link = SensorLink()
    let domain = Domain()
    let asker = Asker()
    let secrets = Secrets()
    let directory = FileManager.default.temporaryDirectory.appendingPathComponent("faceid-\(UUID().uuidString)")
    private(set) var sync: FaceIDLinkSync!
    let nonce: [UInt8] = (0..<16).map { UInt8($0) }
    let enrolmentNonce: [UInt8] = (0..<32).map { UInt8(0x20 + $0) }
    private var number: UInt64 = 0

    init(front: Bool = true) {
        model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.faceID.offered = true
        model.faceID.biometry = .faceID
        model.phase = .running(.normal)
        model.applicationActive = front
        let link = link
        let seat = seat
        let clock = clock
        sync = FaceIDLinkSync(
            machine: "test", model: model, generations: PairingGenerations(root: directory), secrets: secrets,
            domain: domain, asker: asker, window: { FaceIDWindow(isKey: seat.acts, scene: .foregroundActive) },
            clock: { BiometricLinkRun.systemClock() + MainActor.assumeIsolated { clock.ahead } },
            makeLink: { _ in link })
        model.faceIDChecker = sync
    }

    deinit { try? FileManager.default.removeItem(at: directory) }

    /// Android has booted and the sensor has said hello.
    func bringUp() {
        sync.guestWillStart()
        sync.guestDidBoot()
        sync.didBecomeActive()
        sync.linkEvent(.opened)
        sync.linkEvent(.frame(BiometricFrame(kind: .hello, nonce: nonce, number: 0)))
    }

    @discardableResult
    func enrol() -> UInt64 {
        number += 1
        let subject = BiometricFrame.Subject(user: 10, template: 7, enrolmentNonce: enrolmentNonce, tag: nil)
        sync.linkEvent(
            .frame(
                BiometricFrame(
                    kind: .enrol, nonce: nonce, number: number, payload: BiometricFrame.subjectPayload(subject))))
        return number
    }

    @discardableResult
    func auth(tag: [UInt8]) -> UInt64 {
        number += 1
        let subject = BiometricFrame.Subject(user: 10, template: 7, enrolmentNonce: enrolmentNonce, tag: tag)
        sync.linkEvent(
            .frame(
                BiometricFrame(
                    kind: .auth, nonce: nonce, number: number, payload: BiometricFrame.subjectPayload(subject))))
        return number
    }

    func cancel(_ request: UInt64) {
        sync.linkEvent(.frame(BiometricFrame(kind: .cancel, nonce: nonce, number: request)))
    }

    /// The tag a matching setup was answered with.
    var issuedTag: [UInt8]? {
        link.results.first.flatMap {
            $0.payload.count == 1 + BiometricProtocol.secretSize ? Array($0.payload.dropFirst()) : nil
        }
    }

    func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    /// The person taps the control and iOS answers.
    func tap() async {
        let before = asker.asked
        model.useFaceID(expected: model.faceID.request?.shown ?? -1)
        _ = await eventually { asker.asked > before || model.faceID.request?.stage != .checking }
    }

    func finish() { sync.stop() }
}

@MainActor
@Suite(.serialized)
struct FaceIDLinkSyncTests {
    @Test func theLinkOpensWhenAndroidHasBootedAndTheControlWaitsForAPerson() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.sync.guestWillStart()
        #expect(rig.link.opens == 0, "nothing connects before Android has booted")
        rig.sync.guestDidBoot()
        #expect(rig.link.opens == 1)
        rig.sync.didBecomeActive()
        rig.sync.linkEvent(.opened)
        rig.sync.linkEvent(.frame(BiometricFrame(kind: .hello, nonce: rig.nonce, number: 0)))
        #expect(rig.link.sent.map(\.kind) == [.ready])
        #expect(rig.model.faceID.request == nil)
    }

    @Test func noTapNoScan() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        let request = rig.enrol()
        #expect(request == 1)
        #expect(rig.model.faceID.request?.kind == .setup)
        #expect(rig.model.faceID.request?.stage == .waiting)
        // Android is waiting, the control is up, and nothing has asked iOS or told Android anything.
        try await Task.sleep(for: .milliseconds(300))
        #expect(rig.asker.asked == 0)
        #expect(rig.link.results.isEmpty)
        // A request that no person acts on is left to Android's own minute: nothing says it matched.
        rig.cancel(request)
        #expect(rig.model.faceID.request == nil)
        #expect(rig.asker.asked == 0)
        #expect(rig.link.results.allSatisfy { $0.payload.first != BiometricFrame.Outcome.match.rawValue })
    }

    @Test func aSetupAndAScanMatchOnlyAfterATapAndIOSsYes() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        #expect(await rig.eventually { rig.link.lastOutcome == .match })
        #expect(rig.asker.asked == 1)
        let tag = try #require(rig.issuedTag)
        #expect(tag.count == BiometricProtocol.secretSize)
        #expect(rig.model.faceID.request == nil)
        #expect(rig.model.faceID.added)

        rig.auth(tag: tag)
        #expect(rig.model.faceID.request?.kind == .scan)
        #expect(rig.asker.asked == 1, "a scan asks nothing before the person's tap")
        await rig.tap()
        #expect(await rig.eventually { rig.link.results.count == 2 })
        #expect(rig.link.lastOutcome == .match)
        #expect(rig.asker.asked == 2)
        #expect(rig.model.faceID.request == nil)
    }

    @Test func aScanThatIOSDoesNotRecogniseIsAMissAndTheNextTryTakesATap() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        _ = await rig.eventually { rig.link.results.count == 1 }
        let tag = try #require(rig.issuedTag)

        rig.asker.answers = [.notRecognized, .matched]
        rig.auth(tag: tag)
        await rig.tap()
        #expect(await rig.eventually { rig.link.results.count == 2 })
        #expect(rig.link.lastOutcome == .miss)
        #expect(rig.model.faceID.request?.stage == .notRecognized)
        // Android asks again at once; the card that said so stays, and nothing asks iOS before the next tap.
        rig.auth(tag: tag)
        #expect(rig.model.faceID.request?.stage == .notRecognized)
        #expect(rig.asker.asked == 2)
        await rig.tap()
        #expect(await rig.eventually { rig.link.results.count == 3 })
        #expect(rig.link.lastOutcome == .match)
        #expect(rig.model.faceID.request == nil)
    }

    @Test func aSetupThatIOSDoesNotRecogniseFailsAndItsControlGoes() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        rig.asker.answers = [.notRecognized]
        await rig.tap()
        #expect(await rig.eventually { rig.link.results.count == 1 })
        #expect(rig.link.lastOutcome == .unavailable)
        #expect(rig.model.faceID.request == nil)
        #expect(rig.model.faceID.failure == nil)
        #expect(!rig.model.faceID.added)
    }

    @Test func aScanWhoseSecretCannotBeReadNowOffersARetryAndSaysNothing() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        _ = await rig.eventually { rig.link.results.count == 1 }
        let tag = try #require(rig.issuedTag)

        rig.auth(tag: tag)
        rig.secrets.unreadable = true
        await rig.tap()
        // The control is back as it was, with no notice: nothing the person did is wrong, and Android is not told.
        #expect(rig.model.faceID.request?.kind == .scan)
        #expect(rig.model.faceID.request?.stage == .waiting)
        #expect(rig.model.faceID.failure == nil)
        #expect(!rig.model.faceID.facesChanged)
        #expect(rig.link.results.count == 1)
        #expect(rig.asker.asked == 1)
        // Readable again: the same request goes on.
        rig.secrets.unreadable = false
        await rig.tap()
        #expect(await rig.eventually { rig.link.results.count == 2 })
        #expect(rig.link.lastOutcome == .match)
    }

    @Test func theCloseOfTheControlAnswersCancelAndAsksNothing() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        rig.model.cancelFaceIDRequest(expected: rig.model.faceID.request?.shown ?? -1)
        #expect(rig.link.lastOutcome == .cancel)
        #expect(rig.model.faceID.request == nil)
        #expect(rig.asker.asked == 0)
    }

    /// Android's lock screen asks again about half a second after a close. A touch on Android's screen and the
    /// Power key are the person's own asking.
    @Test func aScanAskedAgainAfterACloseWaitsForATouchOnAndroidOrThePowerKey() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let rig = Rig()
        defer { rig.finish() }
        rig.model.voiceOverRunning = { true }
        rig.model.followVoiceOver()
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        #expect(await rig.eventually { rig.link.results.count == 1 })
        let tag = try #require(rig.issuedTag)
        let controller = ScreenTree.host(
            ZStack {
                GuestLayer()
                SessionView(mode: .normal)
            }, model: rig.model, in: lease)
        func display(in view: UIView) -> GuestMetalView? {
            view as? GuestMetalView ?? view.subviews.lazy.compactMap { display(in: $0) }.first
        }
        let picture = try #require(
            await ScreenTree.eventually { display(in: controller.view) }, "no picture of Android")
        let power = try #require(
            await ScreenTree.eventually {
                ScreenTree.nodes(in: controller.view).first {
                    $0.isAccessibilityElement && $0.accessibilityLabel == KeyBar.Key.power.label
                }
            }, "no Power key: is ApplicationAccessibilityEnabled set?")
        func close() { rig.model.cancelFaceIDRequest(expected: rig.model.faceID.request?.shown ?? -1) }

        rig.auth(tag: tag)
        close()
        rig.auth(tag: tag)
        #expect(rig.model.faceID.request == nil, "Android asked again by itself")
        #expect(power.accessibilityActivate())
        #expect(rig.model.faceID.request?.stage == .waiting)

        close()
        picture.touchesBegan([], with: nil)
        rig.auth(tag: tag)
        #expect(rig.model.faceID.request?.stage == .waiting)
    }

    @Test func aCheckThatIOSCancelsIsACancelAndAWithdrawnRequestClosesTheSheet() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.asker.answers = [.cancelled]
        let first = rig.enrol()
        await rig.tap()
        #expect(await rig.eventually { rig.link.lastOutcome == .cancel })
        _ = first

        rig.asker.held = true
        rig.enrol()
        await rig.tap()
        #expect(rig.model.faceID.request?.stage == .checking)
        #expect(rig.asker.asked == 2)
        // Android's own minute ends the request while iOS's sheet is up: the sheet is closed, nothing matches.
        rig.cancel(2)
        #expect(await rig.eventually { rig.asker.abandoned == 1 })
        #expect(rig.model.faceID.request == nil)
        #expect(rig.link.results.allSatisfy { $0.payload.first != BiometricFrame.Outcome.match.rawValue })
    }

    @Test func changedFacesMakeTheOldTagWorthlessAndSayTheFingerprintIsToBeAddedAgain() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        _ = await rig.eventually { rig.link.results.count == 1 }
        let tag = try #require(rig.issuedTag)

        rig.domain.state = .hash([9, 9, 9, 9])
        rig.auth(tag: tag)
        await rig.tap()
        #expect(await rig.eventually { rig.link.results.count == 2 })
        #expect(rig.link.lastOutcome == .unavailable)
        #expect(rig.model.faceID.facesChanged)
        #expect(rig.model.faceID.failure == .facesChanged)
        #expect(rig.model.faceID.request == nil)
    }

    @Test func aRequestWhileTheApplicationIsNotInFrontIsAnsweredUnavailableAtOnce() async throws {
        let rig = Rig(front: false)
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        #expect(rig.model.faceID.request == nil)
        #expect(rig.link.lastOutcome == .unavailable)
        #expect(rig.asker.asked == 0)
    }

    @Test func leavingTheFrontWhileTheControlWaitsCancelsTheRequest() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        rig.model.applicationActive = false
        rig.sync.willResignActive()
        #expect(rig.model.faceID.request == nil)
        #expect(rig.link.lastOutcome == .cancel)
        #expect(rig.asker.asked == 0)
    }

    @Test func aLostLinkIsSaidAndNeverAWait() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        rig.sync.linkEvent(.lost)
        #expect(rig.model.faceID.request == nil)
        #expect(rig.model.faceID.linkLost)
        #expect(rig.model.faceID.failure == .linkLost)
        // A new run starts with the failure forgotten.
        rig.model.faceIDRunBegan()
        #expect(!rig.model.faceID.linkLost)
    }

    /// The person stops Android, or it powers off or restarts: its sensor goes with it, and nothing is said.
    @Test func aLinkThatGoesWithAnAndroidThatIsGoingDownIsNoNotice() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        rig.sync.guestIsGoingDown()
        rig.sync.linkEvent(.lost)
        #expect(rig.model.faceID.request == nil)
        #expect(!rig.model.faceID.linkLost)
        #expect(rig.model.faceID.failure == nil)
    }

    @Test func aLossOfOneBootIsNoNoticeInTheNextOne() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.sync.linkEvent(.lost)
        #expect(rig.model.faceID.linkLost && rig.model.faceID.failure == .linkLost)
        // Android restarts in place: its sensor is asked for again, and the old loss is not this boot's.
        rig.sync.guestWillStart()
        #expect(!rig.model.faceID.linkLost)
        #expect(rig.model.faceID.failure == nil)
    }

    @Test func aSensorThatEndedItsLinkBeforeItsHelloIsSaidToBeLost() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.sync.guestWillStart()
        rig.sync.guestDidBoot()
        rig.sync.linkEvent(.opened)
        rig.sync.linkEvent(.lost)
        #expect(rig.model.faceID.linkLost)
        #expect(rig.model.faceID.failure == .linkLost)
    }

    @Test func aNoticeOfAnotherKindStaysWhenAnotherBootBegins() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.model.faceIDFacesChanged()
        rig.sync.guestWillStart()
        #expect(rig.model.faceID.failure == .facesChanged)
    }

    @Test func theEndOfTheRunClosesTheLinkTheControlAndAWaitingCheck() async throws {
        let rig = Rig()
        rig.bringUp()
        rig.asker.held = true
        rig.enrol()
        await rig.tap()
        #expect(rig.model.faceID.request?.stage == .checking)
        rig.sync.stop()
        #expect(rig.link.closes >= 1)
        #expect(rig.model.faceID.request == nil)
        // Nothing a stopped run hears reaches the screens.
        rig.sync.linkEvent(.frame(BiometricFrame(kind: .enrol, nonce: rig.nonce, number: 9, payload: [])))
        #expect(rig.model.faceID.request == nil)
        rig.asker.answer(.matched)
    }

    @Test func aGuestThatRestartsHasItsLinkOpenedAgainAndOldRequestsGone() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        rig.sync.guestDidStop()
        #expect(rig.model.faceID.request == nil)
        rig.sync.guestWillStart()
        rig.sync.guestDidBoot()
        #expect(rig.link.opens == 2)
    }

    @Test func aHomePressQueuedBeforeACancelAndANewRequestIsForTheFirstOneOnly() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        _ = await rig.eventually { rig.link.results.count == 1 }
        let tag = try #require(rig.issuedTag)
        rig.auth(tag: tag)
        // The press is made on the first scan and runs after Android withdrew it and asked another.
        let shown = try #require(rig.model.faceID.request?.shown)
        rig.cancel(2)
        rig.auth(tag: tag)
        #expect(rig.model.faceID.request?.shown != shown)
        rig.model.useFaceID(expected: shown)
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.asker.asked == 1, "nobody pressed for the second scan")
        #expect(rig.model.faceID.request?.stage == .waiting)
        #expect(rig.link.results.count == 1)
        // Its own tap answers it.
        await rig.tap()
        #expect(await rig.eventually { rig.link.results.count == 2 })
        #expect(rig.link.lastOutcome == .match)
    }

    @Test func aCoverOverTheGuestEndsTheRequestAndAPressThroughItAsksNothing() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        // Session Settings opens over the guest while Android asks, and the observer has not run yet.
        rig.model.sessionSettingsOpen = true
        #expect(!rig.model.guestHasKeys)
        rig.model.useFaceID(expected: rig.model.faceID.request?.shown ?? -1)
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.asker.asked == 0)
        #expect(rig.link.lastOutcome == .cancel)
        #expect(rig.model.faceID.request == nil)
    }

    // MARK: The press carries the request it was made for

    @Test func theActionOfTheFirstRequestsBannerAfterItsCancelAndTheNextRequestAsksNothing() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        _ = await rig.eventually { rig.link.results.count == 1 }
        let tag = try #require(rig.issuedTag)
        rig.auth(tag: tag)
        // The banner drawn for the first scan, whose person pressed it: the press is handled after Android withdrew
        // that scan and asked another, both of which were processed first.
        let drawn = try #require(rig.model.faceID.request)
        rig.cancel(2)
        rig.auth(tag: tag)
        let next = try #require(rig.model.faceID.request)
        #expect(next.shown != drawn.shown && next.id != drawn.id)
        FaceIDBanner.answer(drawn, in: rig.model)
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.asker.asked == 1, "nobody pressed for the second scan")
        #expect(rig.model.faceID.request == next, "the second scan's control is as it was")
        #expect(rig.link.results.count == 1)
        // Its own banner's press answers it.
        FaceIDBanner.answer(next, in: rig.model)
        #expect(await rig.eventually { rig.link.results.count == 2 })
        #expect(rig.link.lastOutcome == .match)
    }

    @Test func theCloseOfTheFirstRequestsBannerAfterItsCancelAndTheNextRequestCancelsNothing() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        _ = await rig.eventually { rig.link.results.count == 1 }
        let tag = try #require(rig.issuedTag)
        rig.auth(tag: tag)
        let drawn = try #require(rig.model.faceID.request)
        rig.cancel(2)
        rig.auth(tag: tag)
        let next = try #require(rig.model.faceID.request)
        FaceIDBanner.close(drawn, in: rig.model)
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.model.faceID.request == next, "the second scan's control is as it was")
        #expect(rig.link.results.count == 1, "Android was told nothing of the second scan")
        // Its own banner's close cancels it.
        FaceIDBanner.close(next, in: rig.model)
        #expect(await rig.eventually { rig.link.results.count == 2 })
        #expect(rig.link.lastOutcome == .cancel)
        #expect(rig.model.faceID.request == nil)
    }

    @Test func theKeysTapNamesTheShowingTheControlCarriesAndNothingWhileACheckRuns() async throws {
        let rig = Rig()
        defer { rig.finish() }
        #expect(rig.model.faceIDTapShown == nil, "no control, no tap")
        rig.bringUp()
        rig.enrol()
        #expect(rig.model.faceIDTapShown == rig.model.faceID.request?.shown)
        rig.asker.held = true
        await rig.tap()
        #expect(rig.model.faceID.request?.stage == .checking)
        #expect(rig.model.faceIDTapShown == nil, "iOS's sheet is up: the control takes no tap")
        rig.asker.answer(.cancelled)
    }

    // MARK: One predicate for what a person sees and can act on

    @Test func aCardOfTheApplicationsOwnOverAndroidsScreenIsACoverEvenThoughTheKeysAreAndroids() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        let shown = try #require(rig.model.faceID.request?.shown)
        // VoiceOver is on and Android's screen reader is off: the question covers the guest and takes no key from it.
        rig.model.session.reader.card = .ask
        #expect(rig.model.guestHasKeys)
        #expect(!rig.model.guestPictureUncovered)
        rig.model.useFaceID(expected: shown)
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.asker.asked == 0, "the person cannot see the control under the card")
        #expect(rig.link.lastOutcome == .cancel)
        #expect(rig.model.faceID.request == nil)
    }

    @Test func aRequestUnderACoverIsAnsweredUnavailableAtOnce() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.model.busy = BusyState(title: "Working", detail: "", progress: nil)
        #expect(rig.model.guestHasKeys && !rig.model.guestPictureUncovered)
        rig.enrol()
        #expect(rig.model.faceID.request == nil)
        #expect(rig.link.lastOutcome == .unavailable)
        #expect(rig.asker.asked == 0)
    }

    @Test func theLowSpaceScreenIsACoverToo() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.model.spacePause = SpacePause(freeBytes: 0, stage: .pausing)
        #expect(rig.model.guestHasKeys && !rig.model.guestPictureUncovered)
        rig.enrol()
        #expect(rig.model.faceID.request == nil)
        #expect(rig.link.lastOutcome == .unavailable)
        #expect(rig.asker.asked == 0)
    }

    @Test func aWindowThatIsNotKeyOrASceneThatIsNotActiveIsNoPlaceToAct() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.seat.acts = false
        rig.enrol()
        #expect(rig.model.faceID.request == nil)
        #expect(rig.link.lastOutcome == .unavailable)
        // The control was shown, and then another window took the key: the press is refused.
        rig.seat.acts = true
        rig.enrol()
        let shown = try #require(rig.model.faceID.request?.shown)
        rig.seat.acts = false
        rig.model.useFaceID(expected: shown)
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.asker.asked == 0)
        #expect(rig.link.lastOutcome == .cancel)
        #expect(rig.model.faceID.request == nil)
    }

    @Test func iOSsOwnSheetMakingTheSceneInactiveIsNoCoverAndTheYesIsDeliveredOnReturn() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.asker.held = true
        rig.enrol()
        await rig.tap()
        #expect(rig.model.faceID.request?.stage == .checking)
        // The sheet is up: the application and its scene are inactive, the window is the same, nothing covers it.
        rig.model.applicationActive = false
        rig.seat.acts = false
        rig.sync.willResignActive()
        rig.asker.answer(.matched)
        try await Task.sleep(for: .milliseconds(100))
        // The sheet is slow to leave: how long it takes is iOS's.
        rig.clock.ahead = 5_000
        #expect(rig.link.results.isEmpty, "iOS's yes waits for the application to be in front again")
        #expect(rig.model.faceID.request?.stage == .checking, "and so does the control")
        // The scene says active before the application does.
        rig.seat.acts = true
        rig.sync.didBecomeActive()
        #expect(rig.link.results.isEmpty)
        rig.model.applicationActive = true
        rig.sync.didBecomeActive()
        #expect(await rig.eventually { rig.model.faceID.request == nil })
        #expect(rig.link.results.count == 1 && rig.link.lastOutcome == .match)
        #expect(rig.model.faceID.added)
    }

    /// iOS did not know the face, and its sheet is still there when the sensor asks for the next try.
    @Test func theNextTryOfAMissIsOnTheSameCardOnceTheSheetHasGone() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        #expect(await rig.eventually { rig.link.lastOutcome == .match })
        let tag = try #require(rig.issuedTag)
        rig.asker.held = true
        rig.auth(tag: tag)
        await rig.tap()
        rig.model.applicationActive = false
        rig.sync.willResignActive()
        rig.asker.answer(.notRecognized)
        #expect(await rig.eventually { rig.link.lastOutcome == .miss })
        rig.auth(tag: tag)
        #expect(await rig.eventually { rig.model.faceID.request?.stage == .notRecognized })
        #expect(rig.link.results.count == 2, "the next try is not refused")
        rig.model.applicationActive = true
        rig.sync.didBecomeActive()
        #expect(rig.model.faceID.request?.stage == .notRecognized)
        await rig.tap()
        #expect(rig.asker.asked == 3)
        rig.asker.answer(.matched)
        #expect(await rig.eventually { rig.link.lastOutcome == .match && rig.model.faceID.request == nil })
        #expect(rig.link.results.count == 3)
    }

    /// iOS took only the window's keys, or only the scene's activity, and told the application nothing of it.
    @Test(arguments: [true, false])
    func aYesWaitsForThePlaceWhereNoEdgeOfTheApplicationCame(told: Bool) async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.asker.held = true
        rig.enrol()
        await rig.tap()
        rig.seat.acts = false
        rig.sync.presentationMayHaveChanged()
        rig.asker.answer(.matched)
        try await Task.sleep(for: .milliseconds(100))
        #expect(rig.link.results.isEmpty && rig.model.faceID.request?.stage == .checking)
        rig.seat.acts = true
        if told { rig.sync.presentationMayHaveChanged() }
        #expect(await rig.eventually { rig.link.lastOutcome == .match }, "with no edge, its own look finds the place")
        #expect(await rig.eventually { rig.model.faceID.request == nil && rig.model.faceID.added })
    }

    @Test func aYesUnderASheetThePersonOpenedIsNoMatch() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.asker.held = true
        rig.enrol()
        await rig.tap()
        rig.model.applicationActive = false
        rig.model.sessionSettingsOpen = true
        rig.asker.answer(.matched)
        #expect(await rig.eventually { rig.link.lastOutcome == .cancel })
        #expect(rig.link.results.count == 1 && rig.model.faceID.request == nil)
    }

    @Test func theLinksLastEventsAreInABugReport() async throws {
        let rig = Rig()
        defer { rig.finish() }
        #expect(rig.model.faceIDReport.entry() == nil)
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        #expect(await rig.eventually { rig.model.faceID.added })
        let diagnostics = rig.directory.appendingPathComponent("diagnostics")
        try FileManager.default.createDirectory(at: diagnostics, withIntermediateDirectories: true)
        rig.model.adoptDiagnostics(in: diagnostics, containers: [], endedOutOfForeground: false)
        let driver = try #require(rig.model.driver as? StubDriver)
        let file = try TestZip.staged(entries: ["bugreport-test.txt": Data("android\n".utf8)])
        driver.bugReport = { _ in file }
        let entries = try TestZip.entries(of: try await rig.model.bugReportWork()({ _ in }))
        let entry = try #require(entries.first { $0.name == BiometricReport.name })
        let text = String(decoding: entry.data, as: UTF8.self)
        #expect(text.contains(" request 1: setup shown\n") && text.contains(" request 1: matched, "))
        #expect(
            text.contains(
                " request 1: iOS answered matched; application active, picture uncovered, window key, scene 0\n"))
    }

    /// Settings asks for a setup and withdraws it at once, then asks again from its next page.
    @Test func aSetupThatIsWithdrawnAtOnceLeavesTheNextOneItsControlAndItsMatch() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.cancel(rig.enrol())
        #expect(rig.model.faceID.request == nil)
        let second = rig.enrol()
        #expect(rig.model.faceID.request?.stage == .waiting)
        await rig.tap()
        #expect(await rig.eventually { rig.link.lastOutcome == .match })
        #expect(rig.link.results.map(\.number) == [second])
        #expect(await rig.eventually { rig.model.faceID.request == nil && rig.model.faceID.added })
    }

    @Test func theViewGoingAwayEndsTheRequest() async throws {
        let rig = Rig()
        defer { rig.finish() }
        rig.bringUp()
        rig.enrol()
        rig.sync.presentationLost()
        #expect(rig.model.faceID.request == nil)
        #expect(rig.link.lastOutcome == .cancel)
    }
}
