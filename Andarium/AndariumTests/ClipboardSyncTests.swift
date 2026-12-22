// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// The clipboard bridge's host half in the application: the machine of the package behind a connection, the
/// device's pasteboard, the keys' gate and a timer. The package's tests hold every row of the machine; these hold
/// what the application adds: which pasteboard calls are made and when, what reaches Android's keyboard, how the
/// connection's events and the clock reach the machine, and the Paste control's slots.
@MainActor
@Suite(.serialized)
struct ClipboardSyncTests {
    // MARK: What is read, and when

    @Test func nothingReadsTheContentOfThePasteboardUntilThePersonPastes() {
        let rig = SyncRig()
        rig.pasteboard.copyOnDevice("on the phone")
        rig.bringUp()
        rig.guest.copy("from android")
        rig.pump()
        rig.wait(600)
        // A copy on Android reached the device and the device's own copy was not read for it.
        #expect(rig.pasteboard.writes.map(\.body.plain) == ["from android"])
        rig.pasteboard.copyOnDevice("typed later")
        _ = rig.sync.gateKey(usage: SyncRig.a, pressed: true)
        _ = rig.sync.gateKey(usage: SyncRig.a, pressed: false)
        rig.sync.willResignActive()
        rig.sync.didBecomeActive()
        rig.pump()
        rig.wait(600)
        #expect(rig.pasteboard.contentReads == 0, "the content was read outside paste(_:)")
        #expect(rig.pasteboard.metadataReads > 0)
    }

    @Test func pasteReadsTheContentOnceAndSendsItToAndroid() throws {
        let rig = SyncRig()
        rig.bringUp()
        rig.pasteboard.copyOnDevice("from the phone", html: "<b>from the phone</b>")
        rig.cmdV()
        #expect(rig.pasteboard.contentReads == 1)
        #expect(rig.guest.appliedSets == [ClipboardFrame.Body(plain: "from the phone", html: "<b>from the phone</b>")])
        // Android pastes with Ctrl+V, and Command never reached it.
        #expect(rig.delivered == SyncRig.controlV)
        #expect(rig.failures == 0)
    }

    @Test func cmdVIsClaimedOnlyWhileTheBridgeIsLive() {
        let rig = SyncRig()
        #expect(!rig.sync.gateClaimsPaste)
        rig.boot()
        #expect(!rig.sync.gateClaimsPaste, "no connection yet")
        rig.sync.didBecomeActive()
        rig.sync.gateResponderChanged(true)
        rig.connect()
        #expect(rig.sync.gateClaimsPaste)
        rig.sync.gateResponderChanged(false)
        #expect(!rig.sync.gateClaimsPaste)
        rig.sync.gateResponderChanged(true)
        rig.sync.willResignActive()
        #expect(!rig.sync.gateClaimsPaste, "the application is away")
    }

    @Test func theVThatIsClaimedGoesUpAndTheOneThatIsNotDoesNot() {
        let rig = SyncRig()
        #expect(rig.sync.gateKey(usage: SyncRig.command, pressed: true) == false)
        #expect(rig.sync.gateKey(usage: SyncRig.v, pressed: true) == false, "no bridge yet: Android gets Cmd-V")
        _ = rig.sync.gateKey(usage: SyncRig.v, pressed: false)
        _ = rig.sync.gateKey(usage: SyncRig.command, pressed: false)
        rig.bringUp()
        rig.delivered.removeAll()
        #expect(rig.sync.gateKey(usage: SyncRig.command, pressed: true) == false)
        #expect(rig.sync.gateKey(usage: SyncRig.v, pressed: true) == true)
        rig.sync.gatePaste()
        rig.pump()
        #expect(rig.sync.gateKey(usage: SyncRig.v, pressed: false) == true)
        #expect(rig.sync.gateKey(usage: SyncRig.command, pressed: false) == false)
    }

    // MARK: What is written, and how

    @Test func anAndroidCopyIsWrittenAsOneItemWithNoOptions() {
        let rig = SyncRig()
        rig.bringUp()
        rig.guest.copy("plain", html: "<i>plain</i>")
        rig.pump()
        rig.wait(600)
        let write = rig.pasteboard.writes.last
        #expect(write?.body == ClipboardFrame.Body(plain: "plain", html: "<i>plain</i>"))
        #expect(write?.options == ClipboardWriteOptions.none, "an ordinary copy is carried by Universal Clipboard")
        #expect(rig.pasteboard.writes.count == 1)
    }

    @Test func aCopyAndroidMarksSensitiveIsLocalExpiresAndGoesWhenAndroidClearsIt() {
        let rig = SyncRig()
        rig.bringUp()
        rig.guest.copy("secret", sensitive: true)
        rig.pump()
        rig.wait(600)
        let write = rig.pasteboard.writes.last
        #expect(write?.body.plain == "secret")
        #expect(write?.options == .sensitive)
        #expect(write?.options.localOnly == true)
        #expect(write?.options.expiresAfterMilliseconds == 120_000)
        // The device's own expiry ends it at two minutes; Android clearing it ends it at once, in front.
        rig.guest.clearClip()
        rig.pump()
        rig.wait(600)
        #expect(rig.pasteboard.clears == 1)
        #expect(rig.pasteboard.text == nil)
    }

    @Test func nothingIsWrittenWhileTheApplicationIsAway() {
        let rig = SyncRig()
        rig.bringUp()
        rig.sync.willResignActive()
        rig.guest.copy("while away")
        rig.pump()
        rig.wait(5_000)
        #expect(rig.pasteboard.writes.isEmpty, "the device's pasteboard was written in the background")
        rig.sync.didBecomeActive()
        rig.pump()
        rig.wait(600)
        #expect(rig.pasteboard.writes.map(\.body.plain) == ["while away"])
    }

    @Test func aSensitiveCopyThatTheDeviceSleptPastItsTwoMinutesIsNotWrittenOnReturn() {
        let rig = SyncRig()
        rig.bringUp()
        rig.guest.copy("first")
        rig.pump()
        // Inside the write spacing of the first, the second is staged.
        rig.guest.copy("secret", sensitive: true)
        rig.pump()
        rig.sync.willResignActive()
        // The device sleeps: the clock the timers run on stands still, the continuous one goes on.
        rig.clock.slept += 180_000
        rig.sync.didBecomeActive()
        rig.pump()
        rig.wait(600)
        #expect(rig.pasteboard.writes.map(\.body.plain) == ["first"], "an expired copy was written with a new life")
    }

    @Test func noWriteIsMadeInsideTheResignationEvenWhenOneIsDue() {
        let rig = SyncRig()
        rig.bringUp()
        rig.guest.copy("first")
        rig.pump()
        // Inside the write spacing of the first, the second is staged.
        rig.guest.copy("second")
        rig.pump()
        rig.clock.now += 501
        rig.sync.willResignActive()
        #expect(rig.pasteboard.writes.map(\.body.plain) == ["first"], "the device's pasteboard was written while resigning")
        rig.sync.didBecomeActive()
        rig.pump()
        rig.wait(600)
        #expect(rig.pasteboard.writes.map(\.body.plain) == ["first", "second"])
    }

    @Test func aPausedGuestReachesTheConnection() {
        let rig = SyncRig()
        rig.bringUp()
        rig.sync.setGuestPaused(true)
        rig.sync.setGuestPaused(false)
        #expect(rig.link.pauses == [true, false])
    }

    @Test func aBridgeWithoutTheCapabilityNeverConnectsAndHoldsNoKey() {
        let rig = SyncRig(capability: false)
        rig.boot()
        rig.sync.didBecomeActive()
        rig.sync.gateResponderChanged(true)
        rig.wait(120_000)
        #expect(rig.link.opens == 0)
        #expect(rig.sync.host.nextWake == nil)
        #expect(!rig.sync.gateClaimsPaste)
        #expect(rig.sync.gateKey(usage: SyncRig.command, pressed: true) == false)
        #expect(rig.sync.gateKey(usage: SyncRig.v, pressed: true) == false)
        #expect(rig.delivered == [
            DeliveredKey(usage: SyncRig.command, pressed: true), DeliveredKey(usage: SyncRig.v, pressed: true),
        ], "with no capability every key reaches Android as typed")
        #expect(rig.pasteboard.contentReads == 0 && rig.pasteboard.writes.isEmpty)
    }

    // MARK: The connection

    @Test func theLinkIsOpenedWhenTheBackoffPassesAndNotBefore() {
        let rig = SyncRig()
        rig.boot()
        #expect(rig.link.opens == 0)
        rig.clock.now += 999
        rig.sync.host.advance()
        #expect(rig.link.opens == 0)
        rig.clock.now += 1
        rig.sync.host.advance()
        #expect(rig.link.opens == 1)
    }

    @Test func aFailedAttemptAndALostLinkMakeTheMachineBackOff() {
        let rig = SyncRig()
        rig.boot()
        rig.clock.now += 1_000
        rig.sync.host.advance()
        rig.sync.linkEvent(.attemptFailed)
        let first = rig.sync.host.nextWake
        #expect(first == rig.clock.now + 2_000, "the delay doubles after a failure")
        rig.clock.now += 2_000
        rig.sync.host.advance()
        #expect(rig.link.opens == 2)
        rig.sync.linkEvent(.opened)
        rig.sync.linkEvent(.lost)
        #expect(rig.link.closes >= 1)
        #expect(rig.sync.host.nextWake != nil)
    }

    @Test func aMalformedFrameClosesTheConnectionAndTheHostTriesAgain() {
        let rig = SyncRig()
        rig.bringUp()
        let closes = rig.link.closes
        rig.sync.linkEvent(.malformed(.length))
        #expect(rig.link.closes > closes)
        #expect(!rig.sync.gateClaimsPaste)
        rig.wait(31_000)
        #expect(rig.link.opens >= 2, "the host connects again")
    }

    @Test func eventsFromAnyThreadReachTheMachineOnTheMainThreadInOrder() async {
        let rig = SyncRig()
        rig.boot()
        rig.clock.now += 1_000
        rig.sync.host.advance()
        let helloG = ClipboardFrame.helloG(epoch: 5, session: 77, seq: 0, eligGen: 1, elig: .eligible, clip: .empty)
        let port = rig.port
        DispatchQueue.global().async {
            port.report(.opened)
            port.report(.frame(helloG))
        }
        for _ in 0..<200 where rig.link.sent.isEmpty { try? await Task.sleep(for: .milliseconds(10)) }
        #expect(rig.link.sent.first?.kind == .helloH, "the host answers HELLO_G with HELLO_H")
    }

    @Test func theTimerWakesTheMachineForTheFirstAttempt() async throws {
        // The real clock and the real timer: the first attempt is one second after the boot.
        let link = FakeClipboardLink()
        let port = SyncEventPort()
        let sync = ClipboardSync(
            capability: true, receivesAndroidCopies: true, pasteboard: FakeDevicePasteboard(), looks: SyncRig.inline,
            deliver: { _, _ in },
            makeLink: { handler in
                port.set(handler)
                return link
            })
        defer { sync.stop() }
        sync.guestWillStart()
        sync.guestDidBoot()
        #expect(link.opens == 0)
        for _ in 0..<300 where link.opens == 0 { try await Task.sleep(for: .milliseconds(10)) }
        #expect(link.opens == 1)
    }

    @Test func stoppingEndsTheConnectionAndTheTimerAndLaterEventsDoNothing() async throws {
        let rig = SyncRig()
        rig.bringUp()
        rig.sync.stop()
        #expect(rig.link.closes >= 1)
        let sent = rig.link.sent.count
        rig.sync.linkEvent(.frame(.helloG(epoch: 9, session: 9, seq: 0, eligGen: 1, elig: .eligible, clip: .empty)))
        rig.sync.linkEvent(.opened)
        #expect(rig.link.sent.count == sent)
        rig.sync.guestWillStart()
        rig.sync.didBecomeActive()
    }

    @Test func theGuestStoppingClosesTheConnectionAndLetsGoOfTheKeysItHeld() {
        let rig = SyncRig()
        rig.bringUp()
        _ = rig.sync.gateKey(usage: SyncRig.command, pressed: true)
        rig.delivered.removeAll()
        let closes = rig.link.closes
        rig.sync.guestDidStop()
        #expect(rig.link.closes > closes)
        #expect(!rig.sync.gateClaimsPaste)
        #expect(rig.sync.host.nextWake == nil)
        // A restart: the next guest starts, boots and connects as the first did.
        rig.sync.guestWillStart()
        rig.sync.guestDidBoot()
        #expect(rig.sync.host.nextWake != nil)
    }

    // MARK: The guest's suspend

    /// A connected sync with a MARK pending: the app is in front, the link is open, and the guest has not echoed.
    private func markPending() -> SyncRig {
        let rig = SyncRig()
        rig.boot()
        rig.sync.didBecomeActive()
        rig.sync.gateResponderChanged(true)
        rig.guest.holdEchoes = true
        rig.connect()
        #expect(rig.sync.host.currentLink == .open && rig.sync.host.currentPhase == .syncing(1))
        return rig
    }

    @Test func aSuspendShorterThanTheMarkDeadlineKeepsTheConnectionAndGivesItsWholeTimeAgain() {
        let rig = markPending()
        let closes = rig.link.closes
        rig.wait(500)
        rig.sync.setGuestPaused(true)
        rig.wait(300)
        rig.sync.setGuestPaused(false)
        rig.pump()
        #expect(rig.link.pauses == [true, false], "the connection is paused with the machine")
        #expect(rig.guest.markNs == [1], "a MARK whose time did not run out is not sent again")
        rig.wait(1_999)
        #expect(rig.sync.host.currentLink == .open && rig.link.closes == closes)
        for frame in rig.guest.releaseEchoes() { rig.sync.linkEvent(.frame(frame)) }
        rig.pump()
        #expect(rig.sync.host.currentPhase == .live)
    }

    @Test func aSuspendLongerThanTheMarkDeadlineEndsNothingAndRetriesTheMarkOnce() {
        let rig = markPending()
        let closes = rig.link.closes
        rig.wait(500)
        rig.sync.setGuestPaused(true)
        rig.wait(60_000)
        #expect(rig.sync.host.currentLink == .open && rig.link.closes == closes, "the deadline did not run across the suspend")
        #expect(rig.guest.markNs == [1])
        rig.sync.setGuestPaused(false)
        rig.pump()
        #expect(rig.sync.host.currentLink == .open && rig.link.closes == closes)
        #expect(rig.guest.markNs == [1, 2], "one immediate retry")
        rig.wait(1_999)
        #expect(rig.guest.markNs == [1, 2] && rig.sync.host.currentLink == .open)
        for frame in rig.guest.releaseEchoes() { rig.sync.linkEvent(.frame(frame)) }
        rig.pump()
        #expect(rig.sync.host.currentPhase == .live && rig.sync.host.currentLink == .open)
    }

    @Test func aSuspendDuringAPendingRetryRetriesAtOnceAtTheResume() {
        let rig = SyncRig()
        rig.boot()
        rig.clock.now += 1_000
        rig.sync.host.advance()
        #expect(rig.link.opens == 1)
        rig.sync.linkEvent(.attemptFailed)
        rig.wait(500)
        rig.sync.setGuestPaused(true)
        rig.wait(60_000)
        #expect(rig.link.opens == 1, "no attempt runs across the suspend")
        rig.sync.setGuestPaused(false)
        #expect(rig.link.opens == 2, "the retry that waited is made at once")
        rig.wait(30_000)
        #expect(rig.link.opens == 2, "once: the attempt is in flight")
    }

    @Test func aGuestThatStopsAnsweringWhileItRunsStillEndsTheConnectionAfterASuspend() {
        let rig = markPending()
        let closes = rig.link.closes
        rig.wait(500)
        rig.sync.setGuestPaused(true)
        rig.wait(300)
        rig.sync.setGuestPaused(false)
        rig.wait(2_000)
        #expect(rig.sync.host.currentLink == .backoff && rig.link.closes > closes)
        #expect(rig.sync.host.currentPhase == .live)
    }

    // MARK: The Paste control

    @Test func aTapLoadsAndItsTextGoesToAndroidAndIsConfirmed() throws {
        let rig = SyncRig()
        rig.bringUp()
        let tap = try #require(rig.sync.pasteControlActivated())
        #expect(rig.pasteboard.contentReads == 0, "the control's providers carry the text, not the pasteboard")
        rig.sync.pasteControlLoaded(tapNo: tap, body: ClipboardFrame.Body(plain: "tapped"))
        rig.pump()
        #expect(rig.guest.appliedSets == [ClipboardFrame.Body(plain: "tapped")])
        #expect(rig.confirmations == 1)
        #expect(rig.failures == 0)
        #expect(rig.delivered.isEmpty, "a tap pastes nothing into Android's focus")
        #expect(rig.pasteboard.contentReads == 0)
    }

    @Test func aTapWithNothingToPasteReportsAFailure() throws {
        let rig = SyncRig()
        rig.bringUp()
        let tap = try #require(rig.sync.pasteControlActivated())
        rig.sync.pasteControlLoaded(tapNo: tap, body: nil)
        rig.pump()
        #expect(rig.failures == 1)
        #expect(rig.confirmations == 0)
        #expect(rig.guest.appliedSets.isEmpty)
    }

    @Test func aTapWhileTheBridgeIsNotLiveHasNoLoadAndReportsAFailure() {
        let rig = SyncRig()
        rig.boot()
        #expect(rig.sync.pasteControlActivated() == nil)
        #expect(rig.failures == 1)
    }

    @Test func aLaterTapCancelsTheLoadOfTheEarlierOneAndOnlyTheLaterOneCounts() throws {
        let rig = SyncRig()
        rig.bringUp()
        var cancelled = 0
        let first = try #require(rig.sync.pasteControlActivated())
        rig.sync.pasteControlLoading { cancelled += 1 }
        let second = try #require(rig.sync.pasteControlActivated())
        #expect(cancelled == 1)
        #expect(second != first)
        // The earlier load answers late and counts for nothing.
        rig.sync.pasteControlLoaded(tapNo: first, body: ClipboardFrame.Body(plain: "stale"))
        rig.pump()
        #expect(rig.guest.appliedSets.isEmpty)
        rig.sync.pasteControlLoaded(tapNo: second, body: ClipboardFrame.Body(plain: "current"))
        rig.pump()
        #expect(rig.guest.appliedSets == [ClipboardFrame.Body(plain: "current")])
        #expect(rig.confirmations == 1)
    }

    @Test func leavingTheApplicationCancelsALoadAndReportsItsFailure() throws {
        let rig = SyncRig()
        rig.bringUp()
        var cancelled = 0
        let tap = try #require(rig.sync.pasteControlActivated())
        rig.sync.pasteControlLoading { cancelled += 1 }
        rig.sync.willResignActive()
        #expect(cancelled == 1)
        #expect(rig.failures == 1)
        rig.sync.pasteControlLoaded(tapNo: tap, body: ClipboardFrame.Body(plain: "late"))
        rig.pump()
        #expect(rig.guest.appliedSets.isEmpty)
    }

    @Test func theSlotsDoNothingUntilSomethingIsAttached() throws {
        let rig = SyncRig()
        rig.bringUp()
        rig.sync.pasteFailed = nil
        rig.sync.pasteConfirmed = nil
        let tap = try #require(rig.sync.pasteControlActivated())
        rig.sync.pasteControlLoaded(tapNo: tap, body: ClipboardFrame.Body(plain: "quiet"))
        rig.pump()
        #expect(rig.guest.appliedSets == [ClipboardFrame.Body(plain: "quiet")])
    }
}
