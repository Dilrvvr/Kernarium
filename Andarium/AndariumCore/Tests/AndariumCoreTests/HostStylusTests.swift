// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

/// Which devices give the guest a stylus from boot.
struct HostStylusTests {
    private func device(_ idiom: HostDevice.Idiom, onVision: Bool = false) -> HostDevice {
        HostDevice(
            name: "device", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000, idiom: idiom, hasHaptics: false, hasCompass: false,
            hasCamera: false, memoryEntitlements: .notApplicable, installation: .standalone, isiOSAppOnVision: onVision)
    }

    @Test func onlyAnIPadHasOne() {
        #expect(device(.pad).hasStylusDevice)
        #expect(!device(.phone).hasStylusDevice)
        #expect(!device(.mac).hasStylusDevice)
    }

    @Test func theIPadAppOnAVisionProHasNoneWhateverItsIdiomSays() {
        // The Vision Pro runs the application as an iPad app: the idiom is the
        // iPad's, the hardware has no Pencil.
        #expect(!device(.pad, onVision: true).hasStylusDevice)
        #expect(!device(.mac, onVision: true).hasStylusDevice)
        #expect(!device(.phone, onVision: true).hasStylusDevice)
    }

    @Test func aHostIsNotOnAVisionProUnlessItSaysSo() {
        #expect(!device(.pad).isiOSAppOnVision)
        #expect(device(.pad).hasStylusDevice)
    }
}
