// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// The Bluetooth setting's saved choice and the access it follows: what the row
// can offer, and what the start is told.
struct BluetoothSwitchTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private let allAuthorizations: [BluetoothAuthorization] = [.notDetermined, .restricted, .denied, .allowedAlways]

    @Test func theChoiceIsOffForANewGuestAndForOneStoredBefore() throws {
        #expect(!Guest.fresh(on: host).bluetooth)
        let before = Data(#"{"cores":2,"memoryMiB":1024,"capacityGiB":8,"microphone":true,"includeInBackups":false}"#.utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: before).bluetooth == false)
    }

    @Test func theChoiceIsKeptAsChosenThroughSaveAndErase() throws {
        var guest = Guest.fresh(on: host)
        guest.bluetooth = true
        let saved = try JSONEncoder().encode(guest)
        #expect(try JSONDecoder().decode(Guest.self, from: saved).bluetooth)
        #expect(try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest.erased)).bluetooth)
        guest.bluetooth = false
        #expect(try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest)).bluetooth == false)
    }

    @Test func theChoiceDoesNotDisturbTheOthersAStoredGuestHas() throws {
        var guest = Guest.fresh(on: host)
        guest.microphone = true
        guest.location = true
        guest.haptics = false
        guest.camera = true
        guest.bluetooth = true
        let decoded = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest))
        #expect(decoded.microphone && decoded.location && !decoded.haptics && decoded.camera && decoded.bluetooth)
        guest.bluetooth = false
        let off = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest))
        #expect(off.microphone && off.location && !off.haptics && off.camera && !off.bluetooth)
    }

    @Test func eachAuthorizationIsTheAccessWhereTheDeviceHasBluetooth() {
        #expect(BluetoothAccess(.notDetermined, available: true) == .notDetermined)
        #expect(BluetoothAccess(.restricted, available: true) == .restricted)
        #expect(BluetoothAccess(.denied, available: true) == .denied)
        #expect(BluetoothAccess(.allowedAlways, available: true) == .allowed)
    }

    @Test func aDeviceWithoutBluetoothIsUnavailableWhateverIOSSays() {
        for authorization in allAuthorizations {
            #expect(BluetoothAccess(authorization, available: false) == .unavailable, "\(authorization)")
        }
    }

    @Test func accessSaysWhatTheRowCanOffer() {
        let all: [BluetoothAccess] = [.unavailable, .notDetermined, .restricted, .denied, .allowed]
        #expect(all.filter(\.refuses) == [.restricted, .denied])
        #expect(all.filter(\.offered) == [.notDetermined, .restricted, .denied, .allowed])
    }

    @Test func theStartIsToldOnlyOfAnAllowedRadio() {
        #expect(BluetoothAccess.allowed.authorization == .allowedAlways)
        #expect(BluetoothAccess.denied.authorization == .denied)
        #expect(BluetoothAccess.restricted.authorization == .restricted)
        #expect(BluetoothAccess.notDetermined.authorization == .notDetermined)
        #expect(BluetoothAccess.unavailable.authorization == .notDetermined)
        for authorization in allAuthorizations {
            // What the system said survives the trip through the row's access.
            #expect(BluetoothAccess(authorization, available: true).authorization == authorization)
        }
    }

    @Test func aStartAsksForBluetoothOnlyWhenTheSwitchIsOnAndTheAccessAllows() {
        let all: [BluetoothAccess] = [.unavailable, .notDetermined, .restricted, .denied, .allowed]
        for on in [false, true] {
            for access in all {
                let asked = BluetoothStart.requested(
                    switchOn: on, authorization: access.authorization, releaseOffers: true, compiledIn: true,
                    simulator: false, availability: .on)
                #expect(asked == (on && access == .allowed), "switch \(on), \(access)")
            }
        }
    }

    // MARK: Bluetooth LE is not available unless the launch says so

    @Test func onlyTheLaunchValueOnMakesBluetoothLEAvailable() {
        #expect(!BluetoothLEAvailability.off.isOn)
        #expect(BluetoothLEAvailability.on.isOn)
        #expect(BluetoothLEAvailability(launchValue: "on") == .on)
        for stated in [nil, "", "ON", "On", "1", "0", "true", "yes", "off", " on", "on ", "on\n"] as [String?] {
            #expect(BluetoothLEAvailability(launchValue: stated) == .off, "\(String(describing: stated))")
        }
    }

    @Test func withBluetoothLEOffNoStartAsksForBluetoothWhateverElseHolds() {
        let all: [BluetoothAccess] = [.unavailable, .notDetermined, .restricted, .denied, .allowed]
        for on in [false, true] {
            for access in all {
                for offers in [false, true] {
                    for simulator in [false, true] {
                        // The stored switch and a radio that is allowed do not matter: nothing is asked.
                        let comment = "switch \(on), \(access), release \(offers), simulator \(simulator)"
                        #expect(
                            !BluetoothStart.requested(
                                switchOn: on, authorization: access.authorization, releaseOffers: offers,
                                compiledIn: true, simulator: simulator, availability: .off), "\(comment)")
                        // A start that is not told the launch's value is off too.
                        #expect(
                            !BluetoothStart.requested(
                                switchOn: on, authorization: access.authorization, releaseOffers: offers,
                                compiledIn: true, simulator: simulator), "\(comment), no value")
                    }
                }
            }
        }
    }

    @Test func aStoredSwitchIsKeptWhateverTheAvailabilityIs() throws {
        for availability in [BluetoothLEAvailability.off, .on] {
            var guest = Guest.fresh(on: host)
            guest.bluetooth = true
            // The value is read by the start's rule and by nothing that writes the guest.
            _ = BluetoothStart.requested(
                switchOn: guest.bluetooth, authorization: .allowedAlways, releaseOffers: true, compiledIn: true,
                simulator: false, availability: availability)
            #expect(try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest)).bluetooth, "\(availability)")
        }
    }
}
