// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import LocalAuthentication
import Security
import UIKit
import os

// MARK: What the device keeps

/// The app's secret for the tags of a setup: 32 random bytes in the Keychain, on
/// this device only (not synchronised, not in a backup another device can restore),
/// readable after the first unlock. It is made at the first setup, never replaced
/// where it cannot be read, and kept when an Android is erased or deleted: what ends
/// a tag with an Android is the machine's generation (`PairingGenerations`).
nonisolated struct KeychainPairingSecrets: PairingSecretStore {
    static let defaultService = "com.imxieyi.andarium.faceid"
    private static let account = "pairing-secret"
    /// Finding the secret and making it are one step.
    private static let creation = NSLock()

    /// Names the item: a test uses its own.
    let service: String

    init(service: String = KeychainPairingSecrets.defaultService) { self.service = service }

    func read() -> PairingSecretRead {
        var query = base()
        query[kSecReturnData as String] = true
        query[kSecMatchLimit as String] = kSecMatchLimitOne
        var item: CFTypeRef?
        switch SecItemCopyMatching(query as CFDictionary, &item) {
        case errSecSuccess:
            guard let data = item as? Data, data.count == BiometricProtocol.secretSize else { return .unreadable }
            return .present(Array(data))
        case errSecItemNotFound:
            return .absent
        default:
            return .unreadable
        }
    }

    func createIfAbsent() -> PairingSecretRead {
        Self.creation.lock()
        defer { Self.creation.unlock() }
        switch read() {
        case .absent: break
        case let found: return found
        }
        var bytes = [UInt8](repeating: 0, count: BiometricProtocol.secretSize)
        guard SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes) == errSecSuccess else { return .unreadable }
        var attributes = base()
        attributes[kSecValueData as String] = Data(bytes)
        attributes[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
        switch SecItemAdd(attributes as CFDictionary, nil) {
        case errSecSuccess: return .present(bytes)
        // Another maker won: its secret stands.
        case errSecDuplicateItem: return read()
        default: return .unreadable
        }
    }

    private func base() -> [String: Any] {
        [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: Self.account,
            kSecAttrSynchronizable as String: false,
            kSecUseDataProtectionKeychain as String: true,
        ]
    }

    /// Whether this installation may keep Keychain items at all. A copy of Andarium that another
    /// application runs, or that was signed without them, may not.
    func mayKeepItems() -> Bool {
        var query = base()
        query[kSecAttrAccount as String] = "probe-\(UUID().uuidString)"
        query[kSecReturnData as String] = true
        return SecItemCopyMatching(query as CFDictionary, nil) != errSecMissingEntitlement
    }
}

/// What the device's faces or fingers are, as iOS keeps them: the state hash of
/// a fresh context, which changes when one is added or removed. It never leaves
/// the device and no log line holds it.
final class SystemFaceIDDomain: BiometricDomainReading {
    func read() -> BiometricDomain {
        let context = LAContext()
        // The reading needs the policy asked about first; a lockout still has its state.
        var error: NSError?
        _ = context.canEvaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, error: &error)
        guard let hash = context.domainState.biometry.stateHash, !hash.isEmpty else { return .unavailable }
        return .hash(Array(hash))
    }
}

/// The question to iOS, which the control's tap starts: one fresh context for each, and a way to
/// close its sheet when Android no longer wants the answer.
final class SystemFaceIDDeviceAsk: BiometricDeviceAsking {
    private var current: LAContext?
    private let trace: (String) -> Void

    init(trace: @escaping (String) -> Void) { self.trace = trace }

    func ask(reason: String) async -> BiometricDeviceResult {
        let context = LAContext()
        context.localizedFallbackTitle = ""
        context.touchIDAuthenticationAllowableReuseDuration = 0
        current = context
        defer {
            if current === context { current = nil }
            context.invalidate()
        }
        do {
            try await context.evaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, localizedReason: reason)
            return .matched
        } catch let error as LAError {
            trace("iOS's own error is \(error.code.rawValue)")
            return BiometricDeviceResult(SystemFaceIDCheck.result(error.code, biometry: context.biometryType))
        } catch {
            trace("iOS's own error is another domain's")
            return .cancelled
        }
    }

    func abandon() {
        current?.invalidate()
        current = nil
    }
}

extension BiometricDeviceResult {
    init(_ result: FaceIDCheckResult) {
        self =
            switch result {
            case .matched: .matched
            case .notRecognized: .notRecognized
            // A retry is the machine's own answer, never iOS's.
            case .cancelled, .retry: .cancelled
            case .lockedOut: .lockedOut
            case .denied: .denied
            case .notReady: .notReady
            }
    }
}

// MARK: The install

/// Whether this installation can use Face ID in Android at all, which the switch's row says before
/// the person turns it on.
enum FaceIDInstall {
    /// An install that has no usage text for Face ID (iOS then refuses it) or that may keep no
    /// Keychain item (the secret of a setup has no place) cannot be paired.
    static func cannotPair(infoHasFaceIDUsageText: Bool, keychainMayKeepItems: Bool) -> Bool {
        !infoHasFaceIDUsageText || !keychainMayKeepItems
    }

    /// What the device has and what the install allows.
    static func reading(
        device: @MainActor () -> (HostBiometry?, FaceIDAvailability) = SystemFaceIDCheck.availability,
        info: [String: Any]? = Bundle.main.infoDictionary,
        secrets: KeychainPairingSecrets = KeychainPairingSecrets()
    ) -> (HostBiometry?, FaceIDAvailability) {
        let (biometry, availability) = device()
        let text = (info?["NSFaceIDUsageDescription"] as? String).map { !$0.isEmpty } ?? false
        guard !cannotPair(infoHasFaceIDUsageText: text, keychainMayKeepItems: secrets.mayKeepItems()) else {
            return (biometry, .install)
        }
        return (biometry, availability)
    }
}

// MARK: The model

extension AppModel {
    /// The run asks Android's sensor to exist (`biometric` in the product name): this copy's release
    /// has it, the person turned it on for this guest and the device has Face ID or Touch ID.
    func faceIDRequested(for guest: Guest) -> Bool {
        faceID.offered && guest.faceID && faceID.biometry != nil
    }

    /// What the device has and whether the switch can be turned on, read when Home shows, when the
    /// application returns and when the person turns the switch on; never during a run. Nothing is read
    /// where the release has no sensor or where nothing gave a reading (a preview).
    func refreshFaceIDAvailability() {
        guard faceID.offered, let read = faceIDAvailabilityReader else { return }
        switch phase {
        case .booting, .running: return
        case .home, .failed: break
        }
        (faceID.biometry, faceID.availability) = read()
    }

    /// A run begins: what the last one said of the connection is over.
    func faceIDRunBegan() {
        faceIDBootBegan()
        faceID.request = nil
    }

    /// A boot begins, the run's first or Android's restart in place: the sensor is asked for again, and what the
    /// boot before said of the connection is no news of this one.
    func faceIDBootBegan() {
        faceID.linkLost = false
        if faceID.failure == .linkLost { dismissFaceIDFailure() }
    }
}

/// What the person does to the run's link to the sensor, beside asking for a check.
@MainActor
protocol FaceIDLinking: AnyObject {
    /// The control's close.
    func personCancelled(shown: Int)
    /// Something done in Android, and the Power key, which asks it again.
    func personActed()
    func personAsksAgain()
}

// MARK: The run

/// What iOS says of the window and the scene Android's screen is in.
struct FaceIDWindow: Equatable {
    var isKey: Bool
    var scene: UIScene.ActivationState
    /// A person can act in the key window of an active scene.
    var acts: Bool { isKey && scene == .foregroundActive }
}

/// The host's half of Android's fingerprint sensor in a run, as the model's `FaceIDChecking`: the
/// control's tap asks it, `BiometricLinkRun` does everything the system does, and this maps what it answers
/// onto the control. Nothing here decides whether Android is told "match".
@MainActor
final class FaceIDLinkSync: FaceIDChecking, FaceIDLinking {
    private static let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "Andarium", category: "faceid")

    let run: BiometricLinkRun
    private let screen: ModelScreen

    /// `presentation` says where a person sees Android's screen now (the window, the scene and the guest's view,
    /// as one value while they are the same), nil where there is none; `window` says whether the window is the key
    /// one and the scene is active. A run that has no windows (a test, a preview) leaves the one it is
    /// given and acts everywhere. `makeLink` builds the connection, which reports its events to the handler it is
    /// given.
    init(
        machine: String, model: AppModel, generations: PairingGenerations,
        secrets: any PairingSecretStore = KeychainPairingSecrets(),
        domain: (any BiometricDomainReading)? = nil,
        asker: (any BiometricDeviceAsking)? = nil,
        presentation: (@MainActor () -> BiometricPresentation?)? = nil,
        window: (@MainActor () -> FaceIDWindow?)? = nil,
        clock: @escaping () -> Int64 = BiometricLinkRun.systemClock,
        makeLink: (@escaping @Sendable (BiometricStream.Event) -> Void) -> any BiometricSensorLink
    ) {
        let fixed = BiometricPresentation()
        let screen = ModelScreen(
            model, presentation: presentation ?? { fixed },
            window: window ?? { FaceIDWindow(isKey: true, scene: .foregroundActive) })
        self.screen = screen
        let trace: (String) -> Void = { [weak model] line in
            FaceIDLinkSync.logger.debug("\(line, privacy: .public)")
            model?.faceIDReport.add(line)
        }
        run = BiometricLinkRun(
            machine: machine, screen: screen, generations: generations, secrets: secrets,
            domain: domain ?? SystemFaceIDDomain(), asker: asker ?? SystemFaceIDDeviceAsk(trace: trace),
            clock: clock, trace: trace, makeLink: makeLink)
    }

    func guestWillStart() {
        screen.bootBegan()
        run.guestWillStart()
    }
    /// Android is stopping, powering off or restarting: its sensor goes with it, and nothing is said of that.
    func guestIsGoingDown() { run.guestIsGoingDown() }
    func guestDidBoot() { run.guestDidBoot() }
    func guestDidStop() { run.guestDidStop() }
    /// Android booted and the guest's record could not say so: no link opens for this boot.
    func bootNotRecorded() { run.bootNotRecorded() }
    func setGuestPaused(_ paused: Bool) { run.setGuestPaused(paused) }
    /// The application went to the background, or a cover came over the guest: what was shown is over.
    func presentationLost() { run.presentationLost() }
    /// A layout or a scene event: where a person sees Android's screen may be another now.
    func presentationMayHaveChanged() { run.presentationMayHaveChanged() }
    func willResignActive() { run.willResignActive() }
    func didBecomeActive() { run.didBecomeActive() }
    func stop() { run.stop() }
    func linkEvent(_ event: BiometricStream.Event) { run.linkEvent(event) }
    func personCancelled(shown: Int) { run.personCancelled(shown: shown) }
    func personActed() { run.personActed() }
    func personAsksAgain() { run.personAsksAgain() }

    func check(reason: String, shown: Int) async -> FaceIDCheckResult {
        switch await run.check(reason: reason, shown: shown) {
        case .matched: return .matched
        case .notRecognized: return .notRecognized
        case .cancelled: return .cancelled
        case .lockedOut: return .lockedOut
        case .denied: return .denied
        case .notReady: return .notReady
        case .retry: return .retry
        // The person has been told to add the fingerprint again (`ModelScreen.facesChanged`).
        case .facesChanged: return .cancelled
        // A request the machine still holds (the next try of a scan that missed) stays on the screen as
        // "not recognized".
        case .withdrawn: return screen.hasRequest ? .notRecognized : .cancelled
        }
    }

    /// The model, as the run's screen.
    @MainActor
    private final class ModelScreen: BiometricScreen {
        private weak var model: AppModel?
        private let seat: @MainActor () -> BiometricPresentation?
        private let window: @MainActor () -> FaceIDWindow?
        init(
            _ model: AppModel, presentation: @escaping @MainActor () -> BiometricPresentation?,
            window: @escaping @MainActor () -> FaceIDWindow?
        ) {
            self.model = model
            seat = presentation
            self.window = window
        }

        /// The guest's picture is what the person sees and can act on: the application is in front and active,
        /// Android's screen is what it shows and nothing covers it (a sheet, an alert, Settings, a card of the
        /// application's own), and it is in the key window of an active scene.
        var presentationHolds: Bool {
            guard let model, model.applicationActive, presentation != nil, window()?.acts == true else { return false }
            return !presentationCovered
        }

        var presentationCovered: Bool {
            guard let model, model.guestPictureUncovered, case .running = model.phase else { return true }
            return false
        }

        var placeInWords: String {
            let window = window()
            return "application \(model?.applicationActive == true ? "active" : "not active"), picture "
                + "\(presentationCovered ? "covered" : "uncovered"), window "
                + "\(window.map { $0.isKey ? "key" : "not key" } ?? "none"), scene \(window?.scene.rawValue ?? -1)"
        }

        var presentation: BiometricPresentation? { seat() }
        var hasRequest: Bool { model?.faceID.request != nil }
        func requestArrived(_ kind: BiometricFrame.Kind, shown: Int) {
            model?.faceIDRequestArrived(kind == .enrol ? .setup : .scan, shown: shown)
        }
        func requestContinued(shown: Int) { model?.faceIDRequestContinued(shown: shown) }
        func requestEnded() { model?.faceIDRequestEnded() }
        func facesChanged() { model?.faceIDFacesChanged() }
        func linkLost() { model?.faceIDLinkLost() }
        func bootBegan() { model?.faceIDBootBegan() }
    }
}
