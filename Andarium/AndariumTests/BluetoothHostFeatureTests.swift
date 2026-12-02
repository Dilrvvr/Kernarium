// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// The boot request's Bluetooth bit, which every build can state: only a run that asked for Bluetooth sets it.
struct BluetoothHostFeatureTests {
    @Test func theBitIsAddedOnlyWhenTheRunAsksForBluetooth() {
        let bluetooth = UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_BLUETOOTH)
        #expect(bluetooth == 16)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false) & bluetooth == 0)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false, bluetooth: true) == bluetooth)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: true, bluetooth: true) == bluetooth | 1)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: true, highRefresh: true, bluetooth: false) & bluetooth == 0)
    }

    @Test func everyCombinationKeepsTheOthersBitsAndAddsOnlyItsOwn() {
        for haptics in [false, true] {
            for orientation in [false, true] {
                for compass in [false, true] {
                    for refresh in [false, true] {
                        let without = LiveRuntime.hostFeatures(
                            hapticsAvailable: haptics, followsDeviceOrientation: orientation, compassAvailable: compass,
                            highRefresh: refresh)
                        let with = LiveRuntime.hostFeatures(
                            hapticsAvailable: haptics, followsDeviceOrientation: orientation, compassAvailable: compass,
                            highRefresh: refresh, bluetooth: true)
                        #expect(with == without | UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_BLUETOOTH))
                        #expect(without & UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_BLUETOOTH) == 0)
                    }
                }
            }
        }
    }
}
