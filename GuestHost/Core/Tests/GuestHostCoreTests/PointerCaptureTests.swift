// SPDX-License-Identifier: GPL-2.0-or-later

import Testing
@testable import GuestHostCore

struct PointerCaptureTests {
    private func front(_ capture: inout PointerCapture) {
        _ = capture.inFront(true)
        _ = capture.mousePlugged(true)
    }

    @Test func androidsCaptureBeginsAndEndsOnlyWhenTheGuestCanHaveIt() {
        var capture = PointerCapture()
        let early = capture.guestCaptured(true)
        #expect(early == .none)
        #expect(!capture.isCapturing)
        _ = capture.inFront(true)
        let begun = capture.mousePlugged(true)
        #expect(begun == .began)
        #expect(capture.isCapturing)
        #expect(capture.wantsLock)
        let ended = capture.guestCaptured(false)
        #expect(ended == .ended)
        #expect(!capture.wantsLock)
    }

    @Test func leavingTheFrontEndsTheCaptureAndTheLock() {
        var capture = PointerCapture()
        front(&capture)
        _ = capture.guestCaptured(true)
        capture.lockHeld(true)
        let left = capture.inFront(false)
        #expect(left == .ended)
        #expect(!capture.wantsLock)
        // Returning finds Android still capturing, and asks again.
        let back = capture.inFront(true)
        #expect(back == .began)
        #expect(capture.wantsLock)
    }

    @Test func anUnpluggedMouseCapturesNothing() {
        var capture = PointerCapture()
        front(&capture)
        _ = capture.guestCaptured(true)
        let unplugged = capture.mousePlugged(false)
        #expect(unplugged == .ended)
        #expect(!capture.isCapturing)
    }

    @Test func rawMotionFlowsUnderTheLock() {
        var capture = PointerCapture()
        front(&capture)
        _ = capture.guestCaptured(true)
        #expect(!capture.forwardsRawMotion)
        capture.lockHeld(true)
        #expect(capture.forwardsRawMotion)
        capture.lockHeld(false)
        #expect(!capture.forwardsRawMotion)
    }

    @Test func aRefusedLockStillGivesRawMotionOverTheDisplay() {
        var capture = PointerCapture()
        front(&capture)
        _ = capture.guestCaptured(true)
        // iOS refused: a window in Stage Manager. The pointer is elsewhere.
        #expect(!capture.forwardsRawMotion)
        capture.pointerOverDisplay(true)
        #expect(capture.forwardsRawMotion)
        capture.pointerOverDisplay(false)
        #expect(!capture.forwardsRawMotion)
    }

    @Test func aRunThatEndsForgetsTheCapture() {
        var capture = PointerCapture()
        front(&capture)
        _ = capture.guestCaptured(true)
        capture.reset()
        #expect(!capture.isCapturing)
        let next = capture.inFront(true)
        let plugged = capture.mousePlugged(true)
        #expect(next == .none)
        #expect(plugged == .none)
    }
}
