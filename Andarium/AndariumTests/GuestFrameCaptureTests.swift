// SPDX-License-Identifier: GPL-2.0-or-later

#if FEEDBACK_MAIL

import Foundation
import Testing

@testable import Andarium

/// How Send feedback reads the runtime's capture of the guest's display: the
/// file of a capture that was made, nothing for every other result, one
/// answer for one capture whichever thread the runtime's callback comes on and
/// whether it comes before or after the entry returns, and no picture, with no
/// wait, where no runtime is loaded or the entry refuses.
@Suite
struct GuestFrameCaptureTests {
    private nonisolated func capture(
        status: Int, bytes: [UInt8]?, size: Int? = nil, then read: (UnsafePointer<kernarium_runtime_capture>) -> Data?
    ) -> Data? {
        var made = kernarium_runtime_capture()
        made.struct_size = UInt32(MemoryLayout<kernarium_runtime_capture>.size)
        made.status = UInt32(status)
        guard let bytes else { return read(&made) }
        return bytes.withUnsafeBufferPointer { buffer in
            made.png = buffer.baseAddress
            made.png_size = size ?? buffer.count
            return read(&made)
        }
    }

    @Test func aCaptureThatWasMadeGivesItsFileUnchanged() {
        let file: [UInt8] = [0x89, 0x50, 0x4E, 0x47, 1, 2, 3]
        let read = capture(status: KERNARIUM_RUNTIME_CAPTURE_OK, bytes: file) { GuestFrameCapture.file(of: $0) }
        #expect(read == Data(file))
    }

    @Test(arguments: [
        KERNARIUM_RUNTIME_CAPTURE_NO_GUEST, KERNARIUM_RUNTIME_CAPTURE_NO_FRAME, KERNARIUM_RUNTIME_CAPTURE_NOT_ON_SCREEN,
        KERNARIUM_RUNTIME_CAPTURE_UNSUPPORTED_ENCODING, KERNARIUM_RUNTIME_CAPTURE_BUSY,
        KERNARIUM_RUNTIME_CAPTURE_GPU_HELD, KERNARIUM_RUNTIME_CAPTURE_FAILED,
    ])
    func everyOtherResultGivesNoPictureWhateverItCarries(status: Int) {
        let read = capture(status: status, bytes: [1, 2, 3]) { GuestFrameCapture.file(of: $0) }
        #expect(read == nil)
    }

    @Test func aCaptureWithNoFileGivesNoPicture() {
        #expect(capture(status: KERNARIUM_RUNTIME_CAPTURE_OK, bytes: nil) { GuestFrameCapture.file(of: $0) } == nil)
        #expect(capture(status: KERNARIUM_RUNTIME_CAPTURE_OK, bytes: [1], size: 0) { GuestFrameCapture.file(of: $0) } == nil)
        #expect(GuestFrameCapture.file(of: nil) == nil)
    }

    /// Where the runtime's callback comes, against the entry's return.
    enum Order: CaseIterable {
        /// Inside the entry's own call: the earliest a callback could come, which the runtime's contract rules out.
        case insideTheEntry
        /// On another thread, finished before the entry returns.
        case onAnotherThreadBeforeTheEntryReturns
        /// On another thread, after the entry returned.
        case afterTheEntryReturned
    }

    /// What a callback needs to be called from another thread: the runtime's own callback and context.
    private struct Delivery: @unchecked Sendable {
        let callback: kernarium_runtime_capture_callback
        let context: UnsafeMutableRawPointer?
    }

    /// An entry that stands in for the runtime's: it answers the capture with `status` and `file` in `order`.
    private nonisolated static func entry(
        answering status: Int, file: [UInt8]?, order: Order
    ) -> GuestFrameCapture.Start {
        { _, callback, context in
            let delivery = Delivery(callback: callback!, context: context)
            let deliver: @Sendable () -> Void = {
                var made = kernarium_runtime_capture()
                made.struct_size = UInt32(MemoryLayout<kernarium_runtime_capture>.size)
                made.status = UInt32(status)
                guard let file else { return delivery.callback(delivery.context, &made) }
                file.withUnsafeBufferPointer { buffer in
                    made.png = buffer.baseAddress
                    made.png_size = buffer.count
                    delivery.callback(delivery.context, &made)
                }
            }
            switch order {
            case .insideTheEntry:
                deliver()
            case .onAnotherThreadBeforeTheEntryReturns:
                let done = DispatchSemaphore(value: 0)
                DispatchQueue.global().async {
                    deliver()
                    done.signal()
                }
                done.wait()
            case .afterTheEntryReturned:
                DispatchQueue.global().asyncAfter(deadline: .now() + .milliseconds(5), execute: deliver)
            }
            return 0
        }
    }

    @Test(arguments: Order.allCases)
    func oneCaptureResumesItsCallerOnceWhereverTheCallbackComes(order: Order) async {
        let file: [UInt8] = [0x89, 0x50, 0x4E, 0x47, 9, 8, 7]
        for _ in 0..<100 {
            let start = Self.entry(answering: KERNARIUM_RUNTIME_CAPTURE_OK, file: file, order: order)
            let picture = await GuestFrameCapture.picture(geometry: UInt32(KERNARIUM_RUNTIME_CAPTURE_SCANOUT), start: start)
            #expect(picture == Data(file))
        }
    }

    @Test(arguments: Order.allCases)
    func aRefusedCaptureGivesNoPictureWhereverTheCallbackComes(order: Order) async {
        let start = Self.entry(answering: KERNARIUM_RUNTIME_CAPTURE_GPU_HELD, file: nil, order: order)
        #expect(await GuestFrameCapture.picture(geometry: UInt32(KERNARIUM_RUNTIME_CAPTURE_PRESENTED), start: start) == nil)
    }

    @Test func anEntryThatRefusesGivesNoPictureAndNoWait() async {
        let started = ContinuousClock.now
        let refused: GuestFrameCapture.Start = { _, _, _ in -EINVAL }
        #expect(await GuestFrameCapture.picture(geometry: UInt32(KERNARIUM_RUNTIME_CAPTURE_PRESENTED), start: refused) == nil)
        #expect(ContinuousClock.now - started < .seconds(5))
    }

    @Test func withNoRuntimeLoadedThereIsNoPictureAndNoWait() async {
        let started = ContinuousClock.now
        #expect(await GuestFrameCapture.presented() == nil)
        #expect(ContinuousClock.now - started < .seconds(5))
    }
}

#endif
