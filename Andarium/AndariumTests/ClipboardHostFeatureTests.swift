// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// The boot request's clipboard bit, which every build can state: only a run that copies text sets it.
struct ClipboardHostFeatureTests {
    @Test func theBitIsAddedOnlyWhenTheRunCopiesText() {
        let clipboard = UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD)
        #expect(clipboard == 32)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false) & clipboard == 0)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false, clipboard: true) == clipboard)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: true, clipboard: true) == clipboard | 1)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: true, bluetooth: true, clipboard: false) & clipboard == 0)
    }

    @Test func everyCombinationKeepsTheOthersBitsAndAddsOnlyItsOwn() {
        for haptics in [false, true] {
            for orientation in [false, true] {
                for compass in [false, true] {
                    for refresh in [false, true] {
                        for bluetooth in [false, true] {
                            let without = LiveRuntime.hostFeatures(
                                hapticsAvailable: haptics, followsDeviceOrientation: orientation,
                                compassAvailable: compass, highRefresh: refresh, bluetooth: bluetooth)
                            let with = LiveRuntime.hostFeatures(
                                hapticsAvailable: haptics, followsDeviceOrientation: orientation,
                                compassAvailable: compass, highRefresh: refresh, bluetooth: bluetooth, clipboard: true)
                            #expect(with == without | UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD))
                            #expect(without & UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD) == 0)
                        }
                    }
                }
            }
        }
    }
}
