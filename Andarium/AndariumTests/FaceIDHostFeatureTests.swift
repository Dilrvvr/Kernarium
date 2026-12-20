// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import LocalAuthentication
@preconcurrency import Security
import Testing

@testable import Andarium

/// The boot request's biometric bit and the run's rules for asking for the sensor.
struct FaceIDHostFeatureTests {
    @Test func theBitIsAddedOnlyWhenTheRunAsksForTheSensor() {
        let biometric = UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC)
        #expect(biometric == 64)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false) & biometric == 0)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false, biometric: true) == biometric)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: true, biometric: true) == biometric | 1)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: true, biometric: false) & biometric == 0)
    }

    @Test func everyCombinationKeepsTheOthersBitsAndAddsOnlyItsOwn() {
        let biometric = UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC)
        for haptics in [false, true] {
            for orientation in [false, true] {
                for compass in [false, true] {
                    for refresh in [false, true] {
                        for clipboard in [false, true] {
                            let without = LiveRuntime.hostFeatures(
                                hapticsAvailable: haptics, followsDeviceOrientation: orientation,
                                compassAvailable: compass, highRefresh: refresh, clipboard: clipboard)
                            let with = LiveRuntime.hostFeatures(
                                hapticsAvailable: haptics, followsDeviceOrientation: orientation,
                                compassAvailable: compass, highRefresh: refresh, clipboard: clipboard,
                                biometric: true)
                            #expect(with == without | biometric)
                            #expect(without & biometric == 0)
                        }
                    }
                }
            }
        }
    }
}

/// What a copy of Andarium needs before it can ask for the sensor, and what it cannot pair without.
@MainActor
struct FaceIDRequestRuleTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func model() -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        return model
    }

    @Test func theRunAsksForTheSensorOnlyWhenEveryConditionHolds() throws {
        let model = model()
        var guest = try #require(model.guest)
        guest.faceID = true
        for offered in [false, true] {
            for biometry in [nil, HostBiometry.faceID, .touchID] {
                for chosen in [false, true] {
                    model.faceID.offered = offered
                    model.faceID.biometry = biometry
                    guest.faceID = chosen
                    let expected = offered && biometry != nil && chosen
                    #expect(
                        model.faceIDRequested(for: guest) == expected,
                        "offered \(offered), biometry \(String(describing: biometry)), chosen \(chosen)")
                }
            }
        }
    }

    @Test func aNewGuestAsksForNothing() throws {
        let model = model()
        model.faceID.offered = true
        model.faceID.biometry = .faceID
        #expect(!model.faceIDRequested(for: try #require(model.guest)))
    }

    @Test func theChoiceIsTheGuestsAndTheSwitchFollowsIt() throws {
        let model = model()
        model.faceID.offered = true
        model.faceID.biometry = .faceID
        #expect(!model.faceID.on)
        model.confirmFaceIDOn()
        #expect(model.guest?.faceID == true)
        #expect(model.faceID.on)
        model.confirmFaceIDOff()
        #expect(model.guest?.faceID == false)
        #expect(!model.faceID.on)
        // Another guest of the same device reads its own choice.
        var other = try #require(model.guest)
        other.faceID = true
        model.guest = other
        #expect(model.faceID.on)
    }

    @Test func anInstallThatCannotKeepTheSecretOrAskIOSCannotPair() {
        #expect(!FaceIDInstall.cannotPair(infoHasFaceIDUsageText: true, keychainMayKeepItems: true))
        #expect(FaceIDInstall.cannotPair(infoHasFaceIDUsageText: false, keychainMayKeepItems: true))
        #expect(FaceIDInstall.cannotPair(infoHasFaceIDUsageText: true, keychainMayKeepItems: false))
        #expect(FaceIDInstall.cannotPair(infoHasFaceIDUsageText: false, keychainMayKeepItems: false))
    }

    nonisolated private static let availabilityRows: [(Bool, LAError.Code?, HostBiometry?, FaceIDAvailability)] = [
        (true, nil, .faceID, .ready),
        (false, .passcodeNotSet, .faceID, .noPasscode),
        (false, .biometryNotEnrolled, .touchID, .notEnrolled),
        (false, .biometryNotAvailable, .faceID, .denied),
        (false, .biometryNotAvailable, nil, .notEnrolled),
        // A temporary lockout says nothing of what is enrolled: it affects matching only.
        (false, .biometryLockout, .faceID, .ready),
        (false, .biometryLockout, .touchID, .ready),
        (false, .appCancel, .faceID, .notEnrolled),
    ]

    @Test(arguments: availabilityRows)
    func theSwitchIsOfferedWhereFacesAreEnrolledEvenWhileTheyAreLockedOut(
        canEvaluate: Bool, error: LAError.Code?, biometry: HostBiometry?, expected: FaceIDAvailability
    ) {
        #expect(SystemFaceIDCheck.availability(canEvaluate: canEvaluate, error: error, biometry: biometry) == expected)
    }

    @Test func aLockoutAtMatchingIsLockedOutAndNeverAChangeOfFaces() {
        #expect(SystemFaceIDCheck.result(.biometryLockout, biometry: .faceID) == .lockedOut)
        #expect(SystemFaceIDCheck.result(.biometryLockout, biometry: .touchID) == .lockedOut)
    }

    @Test func theAvailabilityReadsTheInstallAfterTheDevice() {
        let ready: @MainActor () -> (HostBiometry?, FaceIDAvailability) = { (.faceID, .ready) }
        let withText: [String: Any] = ["NSFaceIDUsageDescription": "Android asks."]
        let secrets = KeychainPairingSecrets(service: "com.imxieyi.andarium.faceid.test-\(UUID().uuidString)")
        #expect(FaceIDInstall.reading(device: ready, info: withText, secrets: secrets).1 == .ready)
        // Without the usage text iOS refuses the question: the install says so, whatever the device has.
        let without = FaceIDInstall.reading(device: ready, info: [:], secrets: secrets)
        #expect(without.0 == .faceID)
        #expect(without.1 == .install)
        #expect(
            FaceIDInstall.reading(device: ready, info: ["NSFaceIDUsageDescription": ""], secrets: secrets).1 == .install
        )
    }

    @Test func theAvailabilityIsNotReadDuringARunOrWhereTheReleaseHasNoSensor() {
        let model = model()
        var reads = 0
        model.faceIDAvailabilityReader = {
            reads += 1
            return (.faceID, .ready)
        }
        model.refreshFaceIDAvailability()
        #expect(reads == 0, "a release without the sensor reads nothing")
        model.faceID.offered = true
        model.phase = .running(.normal)
        model.refreshFaceIDAvailability()
        #expect(reads == 0, "a run reads nothing")
        model.phase = .home
        #expect(reads == 1, "Home reads it when it shows")
        #expect(model.faceID.biometry == .faceID)
        model.refreshFaceIDAvailability()
        #expect(reads == 2, "and again when the person asks (the application's return, the switch)")
    }
}

/// The app's secret as the Keychain keeps it.
struct KeychainPairingSecretsTests {
    private func service() -> String { "com.imxieyi.andarium.faceid.test-\(UUID().uuidString)" }

    private func remove(_ service: String) {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: "pairing-secret",
            kSecAttrSynchronizable as String: false,
            kSecUseDataProtectionKeychain as String: true,
        ]
        SecItemDelete(query as CFDictionary)
    }

    @Test func theSecretIsMadeOnceAndReadAgain() {
        let service = service()
        defer { remove(service) }
        let store = KeychainPairingSecrets(service: service)
        #expect(store.read() == .absent)
        guard case .present(let first) = store.createIfAbsent() else {
            Issue.record("no secret was made")
            return
        }
        #expect(first.count == BiometricProtocol.secretSize)
        #expect(first.contains { $0 != 0 })
        #expect(store.read() == .present(first))
        #expect(store.createIfAbsent() == .present(first))
        #expect(KeychainPairingSecrets(service: service).read() == .present(first))
    }

    @Test func twoServicesKeepTwoSecrets() {
        let one = service()
        let two = service()
        defer {
            remove(one)
            remove(two)
        }
        let first = KeychainPairingSecrets(service: one).createIfAbsent()
        let second = KeychainPairingSecrets(service: two).createIfAbsent()
        #expect(first != second)
    }

    @Test func makersAtTheSameTimeEndWithTheOneSecret() {
        let service = service()
        defer { remove(service) }
        let results = ResultBox()
        let group = DispatchGroup()
        for _ in 0..<8 {
            group.enter()
            Thread.detachNewThread {
                results.add(KeychainPairingSecrets(service: service).createIfAbsent())
                group.leave()
            }
        }
        group.wait()
        #expect(results.all.count == 8)
        #expect(Set(results.all.map { "\($0)" }).count == 1)
        #expect(!results.all.contains(.unreadable))
    }

    @Test func aSecretOfAnotherSizeIsNeverReplaced() {
        let service = service()
        defer { remove(service) }
        let attributes: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: "pairing-secret",
            kSecAttrSynchronizable as String: false,
            kSecUseDataProtectionKeychain as String: true,
            kSecValueData as String: Data([1, 2, 3]),
        ]
        #expect(SecItemAdd(attributes as CFDictionary, nil) == errSecSuccess)
        let store = KeychainPairingSecrets(service: service)
        #expect(store.read() == .unreadable)
        #expect(store.createIfAbsent() == .unreadable)
        #expect(store.read() == .unreadable)
    }

    private final class ResultBox: @unchecked Sendable {
        private let lock = NSLock()
        private var items: [PairingSecretRead] = []
        func add(_ item: PairingSecretRead) { lock.withLock { items.append(item) } }
        var all: [PairingSecretRead] { lock.withLock { items } }
    }
}
