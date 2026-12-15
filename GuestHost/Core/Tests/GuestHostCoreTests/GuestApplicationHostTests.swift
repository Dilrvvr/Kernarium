// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import GuestHostCore

/// Which hosts give the guest a stylus device: an iPad itself, and no host
/// that only has the iPad's idiom.
struct GuestApplicationHostTests {
    @Test func onlyAnIPadHasAStylusDevice() {
        func has(pad: Bool, mac: Bool = false, vision: Bool = false) -> Bool {
            GuestApplicationHost.hasStylusDevice(isPad: pad, isiOSAppOnMac: mac, isiOSAppOnVision: vision)
        }
        #expect(!has(pad: false), "an iPhone")
        #expect(has(pad: true), "an iPad")
        // The iPad app on a Mac or on a Vision Pro has the iPad's idiom.
        #expect(!has(pad: true, mac: true), "the iPad app on a Mac")
        #expect(!has(pad: true, vision: true), "the iPad app on a Vision Pro")
        #expect(!has(pad: true, mac: true, vision: true))
    }

    @Test func aVisionProIsToldBySystemsAnswerAndWithNoneByTheHardwaresName() {
        #expect(GuestApplicationHost.isiOSAppOnVision(answer: true, machine: "iPad16,3"))
        #expect(!GuestApplicationHost.isiOSAppOnVision(answer: false, machine: "RealityDevice14,1"))
        #expect(GuestApplicationHost.isiOSAppOnVision(answer: nil, machine: "RealityDevice14,1"))
        #expect(!GuestApplicationHost.isiOSAppOnVision(answer: nil, machine: "iPad16,3"))
        #expect(!GuestApplicationHost.isiOSAppOnVision(answer: nil, machine: ""))
    }

    @Test func aVisionProWithNoAnswerFromTheSystemHasNoStylusDevice() {
        let vision = GuestApplicationHost.isiOSAppOnVision(answer: nil, machine: "RealityDevice14,1")
        #expect(!GuestApplicationHost.hasStylusDevice(isPad: true, isiOSAppOnMac: false, isiOSAppOnVision: vision))
    }
}
