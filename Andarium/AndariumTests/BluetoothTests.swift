// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// iOS's Bluetooth permission as a test plays it: the access the system reports, and the question it asks the person,
/// answered when the test says.
@MainActor
final class FakeBluetooth: BluetoothAccessSource {
    var access: BluetoothAccess
    private(set) var asked = 0
    private var pending: [@MainActor @Sendable (BluetoothAccess) -> Void] = []

    init(_ access: BluetoothAccess = .notDetermined) { self.access = access }

    func request(_ answered: @escaping @MainActor @Sendable (BluetoothAccess) -> Void) {
        asked += 1
        pending.append(answered)
    }

    /// The person answers the question iOS is showing.
    func answer(_ access: BluetoothAccess) {
        self.access = access
        pending.removeFirst()(access)
    }
}

/// Bluetooth asks iOS when it is turned on, shows itself off and unusable when iOS refuses or the device has none, is
/// read when the guest starts, and keeps the person's choice across launches. Nothing here creates a manager.
@MainActor
struct BluetoothFlowTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private struct Setup {
        let model: AppModel
        let driver: StubDriver
        let system: FakeBluetooth
    }

    private func setup(_ access: BluetoothAccess = .notDetermined, controller: Bool = true, chosen: Bool = false) -> Setup {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18",
            architecture: "arm64, 4 KiB pages", appVersion: "1"
        )
        var guest = Guest.fresh(on: host)
        guest.bluetooth = chosen
        let model = AppModel(guest: guest, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        // A test never opens the system's Settings.
        model.openSettings = {}
        // The rows of Bluetooth LE run with the launch's value on, as a launch that states it has it; the rows of the
        // value off say so (`BluetoothAvailabilityTests`).
        model.bluetoothLE = .on
        let fake = FakeBluetooth(access)
        if controller { model.bluetooth = BluetoothController(model: model, source: fake) }
        return Setup(model: model, driver: driver, system: fake)
    }

    /// What a start would ask for with the model as it stands: the switch and the access the model holds, through the
    /// start's rule.
    private func startAsks(_ model: AppModel) -> Bool {
        BluetoothStart.requested(
            switchOn: model.guest?.bluetooth == true, authorization: model.bluetoothAccess.authorization,
            releaseOffers: true, compiledIn: true, simulator: false, availability: model.bluetoothLE)
    }

    // MARK: The switch

    @Test func itIsOffForANewGuestAndAStartAsksForNothing() {
        let s = setup(.allowed)
        #expect(s.model.guest?.bluetooth == false)
        #expect(!s.model.bluetoothShownOn)
        #expect(!startAsks(s.model))
        #expect(s.system.asked == 0)
    }

    @Test func turningItOnAsksIOSAtOnceAndTheStartAsksOnceItAllows() {
        let s = setup()
        s.model.setBluetooth(true)
        #expect(s.system.asked == 1)
        #expect(s.model.guest?.bluetooth == true)
        #expect(s.model.bluetoothShownOn)
        // Until the person has answered a start asks for nothing.
        #expect(!startAsks(s.model))
        s.system.answer(.allowed)
        #expect(s.model.bluetoothAccess == .allowed)
        #expect(s.model.bluetoothShownOn && startAsks(s.model))
        #expect(s.model.permissionPrompt == nil)
        #expect(s.driver.savedGuest?.bluetooth == true)
    }

    @Test func aRefusalTakesTheChoiceBackAndTheStartAsksForNothing() {
        let s = setup()
        s.model.setBluetooth(true)
        s.system.answer(.denied)
        #expect(s.model.bluetoothAccess == .denied)
        #expect(s.model.guest?.bluetooth == false)
        #expect(!s.model.bluetoothShownOn && !startAsks(s.model))
        #expect(s.driver.savedGuest?.bluetooth == false)
    }

    @Test func iOSIsAskedOnlyOnce() {
        let s = setup()
        s.model.setBluetooth(true)
        s.system.answer(.allowed)
        s.model.setBluetooth(false)
        s.model.setBluetooth(true)
        #expect(s.system.asked == 1)
        #expect(startAsks(s.model))
        s.model.setBluetooth(false)
        #expect(!startAsks(s.model) && s.driver.savedGuest?.bluetooth == false)
    }

    @Test func turningItOffIsImmediateAndAsksNothing() {
        let s = setup()
        s.model.setBluetooth(true)
        // The question is still on screen: turning the switch off answers nothing and cancels the wait.
        s.model.setBluetooth(false)
        #expect(s.model.guest?.bluetooth == false && !s.model.bluetoothShownOn)
        #expect(s.driver.savedGuest?.bluetooth == false)
        #expect(s.system.asked == 1)
        // The answer that comes later does not turn the switch back on.
        s.system.answer(.allowed)
        #expect(s.model.guest?.bluetooth == false && !s.model.bluetoothShownOn)
    }

    @Test func aPreviewWithoutAControllerTakesTheAccessAsGiven() {
        let s = setup(controller: false)
        // The preview states a device with Bluetooth that iOS has not been asked about.
        s.model.bluetoothAccess = .notDetermined
        s.model.setBluetooth(true)
        #expect(s.model.bluetoothShownOn && s.model.bluetoothAccess == .allowed)
    }

    @Test func theChoiceIsStoredWithTheGuestAcrossLaunches() {
        let s = setup(.allowed)
        s.model.setBluetooth(true)
        #expect(s.driver.savedGuest?.bluetooth == true)
        // A launch with the choice stored and access still given finds the switch on.
        let again = setup(.allowed, chosen: true)
        again.model.bluetooth?.refresh()
        #expect(again.model.bluetoothShownOn && startAsks(again.model))
    }

    // MARK: Refused, restricted, absent

    @Test func afterARefusalTheSwitchExplainsAndOffersSettings() {
        let s = setup(.denied)
        var opened = 0
        s.model.openSettings = { opened += 1 }
        s.model.setBluetooth(true)
        #expect(s.model.permissionPrompt == .bluetooth)
        #expect(s.model.guest?.bluetooth == false)
        #expect(s.system.asked == 0)
        #expect(opened == 0)
        s.model.openBluetoothSettings()
        #expect(opened == 1 && s.model.bluetoothAwaitsSettings)
    }

    @Test func allowingItInSettingsTurnsTheSwitchTheyTappedOnWhenAndariumIsActive() {
        let s = setup(.denied)
        s.model.setBluetooth(true)
        s.model.openBluetoothSettings()
        #expect(!s.model.bluetoothShownOn)
        s.system.access = .allowed
        s.model.bluetooth?.refresh()
        #expect(s.model.bluetoothShownOn && startAsks(s.model))
        #expect(s.driver.savedGuest?.bluetooth == true)
        #expect(!s.model.bluetoothAwaitsSettings)
    }

    @Test func comingBackFromSettingsWithoutAccessLeavesTheSwitchOff() {
        let s = setup(.denied)
        s.model.setBluetooth(true)
        s.model.openBluetoothSettings()
        s.model.bluetooth?.refresh()
        #expect(!s.model.bluetoothShownOn && s.model.guest?.bluetooth == false)
        #expect(!s.model.bluetoothAwaitsSettings, "the wait ends with the first answer that is not a question")
        // Access given later, with nobody waiting for it, turns nothing on.
        s.system.access = .allowed
        s.model.bluetooth?.refresh()
        #expect(!s.model.bluetoothShownOn && s.model.guest?.bluetooth == false)
    }

    @Test func accessTakenAwayInTheBackgroundTurnsTheSwitchOffOnActivation() {
        let s = setup(.allowed, chosen: true)
        #expect(s.model.bluetoothShownOn && startAsks(s.model))
        s.system.access = .denied
        s.model.bluetooth?.refresh()
        #expect(!s.model.bluetoothShownOn && s.model.guest?.bluetooth == false)
        #expect(!startAsks(s.model))
        #expect(s.driver.savedGuest?.bluetooth == false)
    }

    @Test func aChoiceWhoseAccessWasResetIsTurnedOffUnlessAQuestionIsUnderWay() {
        let s = setup(.notDetermined, chosen: true)
        // Stored on while iOS has not been asked and nobody is asking: a choice made under access that has ended.
        #expect(!s.model.bluetoothShownOn)
        s.model.bluetooth?.refresh()
        #expect(s.model.guest?.bluetooth == false && s.driver.savedGuest?.bluetooth == false)
    }

    @Test func aRestrictedRadioIsExplainedAndNeverAsked() {
        let s = setup(.restricted)
        s.model.setBluetooth(true)
        #expect(s.model.permissionPrompt == .bluetooth)
        #expect(s.model.guest?.bluetooth == false && s.system.asked == 0)
    }

    @Test func aDeviceWithoutBluetoothCannotTurnItOnAndKeepsAChoiceMadeBefore() {
        let s = setup(.unavailable, chosen: true)
        s.model.bluetooth?.refresh()
        // The row shows the switch off and disabled and a start asks for nothing, but the choice is not taken back.
        #expect(s.model.guest?.bluetooth == true)
        #expect(!s.model.bluetoothShownOn && !s.model.bluetoothAccess.offered)
        #expect(!startAsks(s.model))
        #expect(s.driver.savedGuest == nil, "nothing was written for it")
        s.model.setBluetooth(true)
        #expect(!s.model.bluetoothShownOn)
        #expect(s.model.permissionPrompt == nil && s.system.asked == 0)
        // The device gives access again: the switch is on as the person left it.
        s.system.access = .allowed
        s.model.bluetooth?.refresh()
        #expect(s.model.bluetoothShownOn && startAsks(s.model))
    }

    @Test func aDeviceWithoutBluetoothTurnedOffStaysOff() {
        let s = setup(.unavailable, chosen: false)
        s.model.bluetooth?.refresh()
        s.model.setBluetooth(true)
        #expect(s.model.guest?.bluetooth == false && !s.model.bluetoothShownOn)
        #expect(s.driver.savedGuest == nil)
    }

    @Test func theOtherChoicesAreLeftAlone() {
        let s = setup(.notDetermined)
        s.model.guest?.camera = true
        s.model.guest?.location = true
        s.model.setBluetooth(true)
        s.system.answer(.denied)
        #expect(s.model.guest?.camera == true && s.model.guest?.location == true)
        #expect(s.model.cameraAccess == .unavailable && s.model.permissionPrompt == nil)
    }
}

/// The words of the Bluetooth setting, as the owner approved them, and where each shows.
@MainActor
struct BluetoothWordsTests {
    private let all: [BluetoothAccess] = [.unavailable, .notDetermined, .restricted, .denied, .allowed]

    @Test func theRowIsTitledBluetoothLEAndTheNoteMentionsPairing() {
        #expect(BluetoothWords.title == "Bluetooth LE")
        #expect(BluetoothWords.note == "Only Bluetooth Low Energy devices that don\u{2019}t need pairing.")
    }

    @Test func theNoteIsTheLineWhileTheSwitchCanBeUsedAndTheReasonOtherwise() {
        #expect(BluetoothWords.detail(for: .notDetermined) == BluetoothWords.note)
        #expect(BluetoothWords.detail(for: .allowed) == BluetoothWords.note)
        #expect(BluetoothWords.detail(for: .denied) == "Not allowed in Settings")
        #expect(BluetoothWords.detail(for: .restricted) == "Restricted on this device")
        #expect(BluetoothWords.detail(for: .unavailable) == "This device has no Bluetooth to share.")
    }

    @Test func theNotesForRefusedAccessAreTheOnesTheOtherRowsUse() {
        #expect(BluetoothWords.denied == CameraWords.denied && BluetoothWords.denied == CapabilityWords.microphoneDenied)
        #expect(BluetoothWords.restricted == CameraWords.restricted)
    }

    @Test func onlyAnExplainingSwitchHasAHint() {
        #expect(
            BluetoothWords.hint(for: .denied)
                == "Andarium is not allowed to use Bluetooth. Turning this on offers to open Settings.")
        #expect(
            BluetoothWords.hint(for: .restricted)
                == "Bluetooth is restricted on this device. Turning this on explains why.")
        for access in all where access != .denied && access != .restricted {
            #expect(BluetoothWords.hint(for: access) == "", "\(access)")
        }
    }

    @Test func aRefusalIsExplainedWithAWayToSettings() {
        let alert = BluetoothWords.alert(for: .denied)
        #expect(alert?.title == "Allow Bluetooth access")
        #expect(
            alert?.message
                == "iOS is not allowing Andarium to use Bluetooth. Turn on Bluetooth for Andarium in Settings, then come back to use it."
        )
        #expect(alert?.offersSettings == true)
    }

    @Test func aRestrictionIsExplainedAndNeverOffersSettings() {
        let alert = BluetoothWords.alert(for: .restricted)
        #expect(alert?.title == "Bluetooth is restricted")
        #expect(
            alert?.message
                == "This device\u{2019}s settings, such as Screen Time or a profile, do not let apps use Bluetooth, so Andarium cannot share it."
        )
        #expect(alert?.offersSettings == false)
    }

    @Test func noOtherAccessHasAnAlert() {
        for access in all where access != .denied && access != .restricted {
            #expect(BluetoothWords.alert(for: access) == nil, "\(access)")
        }
    }

    @Test func noApostropheInTheWordsIsAnASCIIOne() {
        let texts = [BluetoothWords.note] + all.compactMap { BluetoothWords.alert(for: $0)?.message }
        for text in texts { #expect(!text.contains("'"), "\(text)") }
    }
}

/// The row's icon is the Bluetooth mark, drawn as a template image of the asset catalog (`BluetoothMark`), not a
/// symbol: it is white in the tile like the symbols of the other rows.
@MainActor
struct BluetoothMarkTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    /// The pixels of `view` drawn at four pixels to the point, as RGBA bytes with their width and height.
    private func pixels<V: View>(of view: V) throws -> (bytes: [UInt8], width: Int, height: Int) {
        let renderer = ImageRenderer(content: view)
        renderer.scale = 4
        let image = try #require(renderer.cgImage)
        var bytes = [UInt8](repeating: 0, count: image.width * image.height * 4)
        let context = try #require(CGContext(
            data: &bytes, width: image.width, height: image.height, bitsPerComponent: 8, bytesPerRow: image.width * 4,
            space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
        context.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
        return (bytes, image.width, image.height)
    }

    private func isWhite(_ pixels: (bytes: [UInt8], width: Int, height: Int), x: Int, y: Int) -> Bool {
        let at = (y * pixels.width + x) * 4
        return pixels.bytes[at] > 230 && pixels.bytes[at + 1] > 230 && pixels.bytes[at + 2] > 230 && pixels.bytes[at + 3] > 230
    }

    @Test func theMarkIsATemplateImageOfTheAssetCatalog() {
        #expect(BluetoothRow.iconAsset == "BluetoothMark")
        let image = UIImage(named: BluetoothRow.iconAsset)
        #expect(image != nil)
        #expect(image?.renderingMode == .alwaysTemplate)
    }

    /// The tile (30 points square, drawn at 120 pixels) holds the rune in white: its spine through the middle from the
    /// top to the bottom, the points on the right where the diagonals turn, and nothing at the corners.
    @Test func theTileDrawsTheRuneInWhite() throws {
        let drawn = try pixels(of: IconTile(asset: BluetoothRow.iconAsset, glyphSize: BluetoothRow.iconHeight, color: .black))
        #expect(drawn.width == 120 && drawn.height == 120)
        let middle = 60
        #expect(isWhite(drawn, x: middle, y: 60), "the spine at the middle")
        #expect(isWhite(drawn, x: middle, y: 60 - 24), "the spine above the middle")
        #expect(isWhite(drawn, x: middle, y: 60 + 24), "the spine below the middle")
        #expect(!isWhite(drawn, x: middle - 18, y: 60), "nothing left of the spine at the crossing")
        #expect(!isWhite(drawn, x: 6, y: 6) && !isWhite(drawn, x: 113, y: 113), "the corners are the tile's")
        var white = 0
        for y in 0..<drawn.height { for x in 0..<drawn.width where isWhite(drawn, x: x, y: y) { white += 1 } }
        let share = Double(white) / Double(drawn.width * drawn.height)
        #expect(share > 0.04 && share < 0.2, "the rune covers \(share) of the tile")
    }

    /// The Bluetooth row's own tile shows the rune: the row is 16 points in from the left and the tile is centred in it.
    @Test func theBluetoothRowShowsTheRuneInItsTile() throws {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.bluetoothReleaseOffers = true
        model.bluetoothLE = .on
        model.bluetoothAccess = .allowed
        let drawn = try pixels(of: BluetoothRow().environment(model).frame(width: 390))
        let centreX = (16 + 15) * 4, centreY = drawn.height / 2
        #expect(isWhite(drawn, x: centreX, y: centreY), "the spine at the middle of the tile")
        #expect(isWhite(drawn, x: centreX, y: centreY - 24), "the spine above")
        #expect(!isWhite(drawn, x: centreX - 18, y: centreY), "nothing left of the spine at the crossing")
    }
}

/// Where the row is offered: a build that has Bluetooth and a release that names it, and only there.
@MainActor
struct BluetoothOfferTests {
    @Test func theRowIsOfferedOnlyWhereTheBuildHasItAndTheReleaseNamesIt() {
        for compiledIn in [false, true] {
            for names in [false, true] {
                #expect(
                    BluetoothFeature.offered(byRelease: names, compiledIn: compiledIn) == (compiledIn && names),
                    "build \(compiledIn), release \(names)")
            }
        }
    }

    @Test func aBuildWithTheConditionHasTheFeature() {
        #if ANDARIUM_BLUETOOTH
        #expect(BluetoothFeature.compiledIn)
        #else
        #expect(!BluetoothFeature.compiledIn)
        #endif
        #expect(BluetoothFeature.offered(byRelease: true) == BluetoothFeature.compiledIn)
        #expect(!BluetoothFeature.offered(byRelease: false))
    }

    @Test func theRowsAreLocationMicrophoneCameraBluetoothHapticsAndBluetoothIsAbsentUnlessOffered() {
        #expect(
            CapabilitiesSection.rows(hapticsAvailable: true, bluetoothOffered: true)
                == [.location, .microphone, .camera, .bluetooth, .haptics])
        #expect(
            CapabilitiesSection.rows(hapticsAvailable: true, bluetoothOffered: false)
                == [.location, .microphone, .camera, .haptics])
        #expect(
            CapabilitiesSection.rows(hapticsAvailable: false, bluetoothOffered: true)
                == [.location, .microphone, .camera, .bluetooth])
        #expect(
            CapabilitiesSection.rows(hapticsAvailable: false, bluetoothOffered: BluetoothFeature.offered(byRelease: false))
                == [.location, .microphone, .camera])
        #expect(
            CapabilitiesSection.rows(
                hapticsAvailable: false, bluetoothOffered: BluetoothFeature.offered(byRelease: true, compiledIn: false))
                == [.location, .microphone, .camera])
    }

    @Test func aNewModelOffersNothing() {
        let model = AppModel(
            guest: nil,
            host: HostDevice(
                name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
                freeStorageBytes: 40_000_000_000),
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        #expect(!model.bluetoothOffered && model.bluetoothAccess == .unavailable)
    }
}

/// The Bluetooth row as VoiceOver finds it in the section: after Camera and before Haptics, one switch read as
/// "Bluetooth LE" with its note, and a hint only where the switch will explain instead of turning on.
@MainActor
@Suite(.serialized)
struct BluetoothRowAccessibilityTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func model(_ access: BluetoothAccess) -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.bluetoothReleaseOffers = true
        model.bluetoothLE = .on
        model.bluetoothAccess = access
        return model
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    /// Every accessibility node under `node`.
    private func nodes(in node: NSObject, depth: Int = 0) -> [NSObject] {
        guard depth < 64 else { return [] }
        var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
        if let view = node as? UIView { children += view.subviews }
        return [node] + children.flatMap { nodes(in: $0, depth: depth + 1) }
    }

    /// The nodes of the Bluetooth row (the ones whose label ends with its title: VoiceOver hears the note and then the
    /// title, as for the other rows), once there are some.
    /// SwiftUI publishes its accessibility elements only while application accessibility is on (the Simulator
    /// preference `ApplicationAccessibilityEnabled`).
    private func bluetoothNodes(of model: AppModel, in lease: HostWindow.Lease) async throws -> [NSObject] {
        let controller = UIHostingController(rootView: CapabilitiesSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        var found: [NSObject] = []
        let drawn = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            found = nodes(in: controller.view).filter { ($0.accessibilityLabel ?? "").hasSuffix("Bluetooth LE") }
            return !found.isEmpty
        }
        try #require(drawn, "the row has no accessibility node")
        return found
    }

    /// The accessibility labels of the section, top to bottom.
    private func labels(of model: AppModel, in lease: HostWindow.Lease) async throws -> [String] {
        let controller = UIHostingController(rootView: CapabilitiesSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        var found: [String] = []
        let drawn = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            found = nodes(in: controller.view).compactMap(\.accessibilityLabel)
            return found.contains { $0.hasSuffix("Bluetooth LE") } && found.contains("Haptics")
        }
        try #require(drawn, "the section's labels: \(found)")
        return found
    }

    @Test func voiceOverReadsTheRowsLocationMicrophoneCameraBluetoothHaptics() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let all = model(.notDetermined)
        all.hapticsAvailable = true
        let found = try await labels(of: all, in: lease)
        let order = ["Location", "Microphone", "Camera", "\(BluetoothWords.note), Bluetooth LE", "Haptics"]
        let at = order.map { found.firstIndex(of: $0) }
        #expect(!at.contains(nil), "\(found)")
        #expect(at.compactMap { $0 } == at.compactMap { $0 }.sorted(), "\(found)")
    }

    @Test func onlyAnExplainingSwitchHasAHint() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let expected: [BluetoothAccess: String] = [
            .denied: "Andarium is not allowed to use Bluetooth. Turning this on offers to open Settings.",
            .restricted: "Bluetooth is restricted on this device. Turning this on explains why.",
            .notDetermined: "", .allowed: "", .unavailable: "",
        ]
        for (access, hint) in expected {
            let found = try await bluetoothNodes(of: model(access), in: lease)
            let hints = Set(found.compactMap(\.accessibilityHint).filter { !$0.isEmpty })
            #expect(hints == (hint.isEmpty ? [] : [hint]), "\(access): \(hints)")
        }
    }

    @Test func theSwitchIsReadAsBluetoothWithItsNote() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let notes: [BluetoothAccess: String] = [
            .notDetermined: BluetoothWords.note, .allowed: BluetoothWords.note, .denied: BluetoothWords.denied,
            .restricted: BluetoothWords.restricted, .unavailable: BluetoothWords.unavailable,
        ]
        for (access, note) in notes {
            let found = try await bluetoothNodes(of: model(access), in: lease)
            #expect(found.contains { $0.accessibilityLabel == "\(note), Bluetooth LE" }, "\(access): \(found.map(\.accessibilityLabel))")
        }
    }
}

#if FEEDBACK_MAIL
/// The mail's information block says what the model holds of Bluetooth, and nothing where nothing is offered.
@MainActor
struct BluetoothFeedbackInformationTests {
    private func model(guest: Bool = true) -> AppModel {
        let host = HostDevice(
            name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)
        return AppModel(
            guest: guest ? Guest.fresh(on: host) : nil, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
    }

    private func bluetoothLine(_ model: AppModel) -> String? {
        model.feedbackInformation().lines.first { $0.hasPrefix("Bluetooth") }
    }

    @Test func aBuildAndReleaseThatOfferBluetoothSayWhereItStands() {
        let model = model()
        model.bluetoothReleaseOffers = true
        model.bluetoothLE = .on
        model.bluetoothAccess = .notDetermined
        #expect(bluetoothLine(model) == "Bluetooth: off")
        model.guest?.bluetooth = true
        #expect(bluetoothLine(model) == "Bluetooth: on, iOS access not asked")
        model.bluetoothAccess = .allowed
        #expect(bluetoothLine(model) == "Bluetooth: on, iOS access allowed")
        #expect(model.feedbackInformation().lines.last == "Bluetooth: on, iOS access allowed")
        model.bluetoothAccess = .denied
        #expect(bluetoothLine(model) == "Bluetooth: on, iOS access not allowed")
        model.bluetoothAccess = .restricted
        #expect(bluetoothLine(model) == "Bluetooth: on, iOS access restricted")
    }

    @Test func thereIsNoLineWhereBluetoothIsNotOffered() {
        let model = model()
        model.bluetoothAccess = .allowed
        model.guest?.bluetooth = true
        // The build or the release does not offer it.
        model.bluetoothLE = .on
        #expect(!model.bluetoothOffered && bluetoothLine(model) == nil)
        // The Simulator has none to say anything of, and before a virtual machine there is no choice.
        model.bluetoothReleaseOffers = true
        model.bluetoothAccess = .unavailable
        #expect(bluetoothLine(model) == nil)
        let without = self.model(guest: false)
        without.bluetoothReleaseOffers = true
        without.bluetoothLE = .on
        without.bluetoothAccess = .allowed
        #expect(bluetoothLine(without) == nil)
    }
}
#endif
