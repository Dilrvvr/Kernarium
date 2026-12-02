// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore
@testable import AndariumFeedbackLogic

/// The Bluetooth line of the information block: English in every language, and there only where the build, the
/// release and the device offer Bluetooth.
struct SendFeedbackBluetoothTests {
    private func information(_ bluetooth: SendFeedbackInformation.Bluetooth?) -> SendFeedbackInformation {
        SendFeedbackInformation(
            appVersion: "1.0", build: "9", configuration: "Debug", deviceModel: "iPhone18,1", systemVersion: "27.2",
            language: "en-US", virtualMachine: nil, androidRelease: "r20", runningSeconds: nil,
            freeSpaceBytes: 44_700_000_000, thermalState: "nominal", bluetooth: bluetooth)
    }

    private func line(on: Bool?, offered: Bool = true, _ access: BluetoothAccess) -> String? {
        SendFeedbackInformation.Bluetooth(switchOn: on, offered: offered, access: access)?.line
    }

    @Test func aSwitchThatIsOffSaysSoWhateverIOSAllows() {
        for access: BluetoothAccess in [.notDetermined, .restricted, .denied, .allowed] {
            #expect(line(on: false, access) == "Bluetooth: off", "\(access)")
        }
    }

    @Test func aSwitchThatIsOnSaysWhatIOSAllows() {
        #expect(line(on: true, .allowed) == "Bluetooth: on, iOS access allowed")
        #expect(line(on: true, .denied) == "Bluetooth: on, iOS access not allowed")
        #expect(line(on: true, .restricted) == "Bluetooth: on, iOS access restricted")
        #expect(line(on: true, .notDetermined) == "Bluetooth: on, iOS access not asked")
    }

    @Test func thereIsNoLineWithoutAGuestABuildOrReleaseThatOffersItOrADeviceThatHasIt() {
        for access: BluetoothAccess in [.notDetermined, .restricted, .denied, .allowed] {
            #expect(line(on: nil, access) == nil, "no virtual machine yet: \(access)")
            #expect(line(on: true, offered: false, access) == nil, "not offered: \(access)")
            #expect(line(on: false, offered: false, access) == nil, "not offered: \(access)")
        }
        // The Simulator has none: no word was approved for it, whatever the switch holds.
        #expect(line(on: false, .unavailable) == nil)
        #expect(line(on: true, .unavailable) == nil)
    }

    @Test func theLineClosesTheBlockAfterTheFrameRateLimit() {
        let withLine = information(.init(switchOn: true, offered: true, access: .allowed))
        #expect(
            withLine.lines.suffix(3) == [
                "Thermal state: nominal", "Frame rate limit when hot: on", "Bluetooth: on, iOS access allowed",
            ])
        #expect(withLine.text.hasSuffix("Bluetooth: on, iOS access allowed"))
        let without = information(nil)
        #expect(without.lines.count + 1 == withLine.lines.count)
        #expect(without.lines.last == "Frame rate limit when hot: on")
        #expect(!without.text.contains("Bluetooth"))
        #expect(Array(withLine.lines.dropLast()) == without.lines)
    }

    @Test func theLineHoldsNothingThatSinglesOutTheDeviceOrThePerson() {
        let states: [(Bool, BluetoothAccess)] = [(false, .allowed), (true, .allowed), (true, .denied), (true, .notDetermined)]
        for (on, access) in states {
            let text = line(on: on, access) ?? ""
            #expect(!text.contains("/") && !text.contains("@"), "\(text)")
        }
    }
}
