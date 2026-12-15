// SPDX-License-Identifier: GPL-2.0-or-later

#if FEEDBACK_MAIL

import Foundation
import Testing

@testable import Andarium

/// How Send feedback reads the runtime's capture of the guest's display: the
/// file of a capture that was made, nothing for every other result, and no
/// picture, with no wait, where no runtime is loaded.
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
        KERNARIUM_RUNTIME_CAPTURE_UNSUPPORTED_ENCODING, KERNARIUM_RUNTIME_CAPTURE_BUSY, KERNARIUM_RUNTIME_CAPTURE_FAILED,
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

    @Test func withNoRuntimeLoadedThereIsNoPictureAndNoWait() async {
        let started = ContinuousClock.now
        #expect(await GuestFrameCapture.presented() == nil)
        #expect(ContinuousClock.now - started < .seconds(5))
    }
}

#endif
