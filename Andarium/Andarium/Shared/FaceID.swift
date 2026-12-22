// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import LocalAuthentication
import SwiftUI

// MARK: What the device has

/// What answers Android's fingerprint sensor on this device.
enum HostBiometry: Equatable {
    case faceID, touchID

    /// Apple's name for it, as iOS writes it in the person's language.
    var name: String {
        switch self {
        case .faceID: String(localized: "Face ID")
        case .touchID: String(localized: "Touch ID")
        }
    }

    var symbol: String {
        switch self {
        case .faceID: "faceid"
        case .touchID: "touchid"
        }
    }
}

/// Whether the switch can be turned on, read when Home shows and when the
/// person turns it on, never during a run.
enum FaceIDAvailability: Equatable {
    case ready
    /// The device has no passcode, so iOS offers no Face ID or Touch ID.
    case noPasscode
    /// The device has the hardware and no face or finger set up.
    case notEnrolled
    /// The person told iOS that Andarium may not use Face ID.
    case denied
    /// This install cannot keep what a setup needs (Andarium inside another app).
    case install
}

// MARK: State

/// A request of Android's sensor that the person can answer: a scan (the lock
/// screen, an app) or a setup (Settings adding a fingerprint). Android does not
/// say which app asks, and nothing it says is shown.
struct FaceIDRequest: Equatable, Identifiable {
    enum Kind: Equatable { case scan, setup }
    enum Stage: Equatable {
        /// Waiting for the person's tap.
        case waiting
        /// iOS's own sheet is up.
        case checking
        /// iOS did not recognize the person: Android keeps asking, and the next
        /// try takes a tap of its own.
        case notRecognized
    }

    let id: Int
    var kind: Kind
    var stage = Stage.waiting
    /// Which showing of the request this is (its number, its boot, its try): a person's act names it, and an act
    /// for another showing is nobody's (`BiometricHost.beginCheck`).
    var shown = 0
}

/// Why a scan could not be answered, said where the control was.
enum FaceIDFailure: Equatable {
    case lockedOut, denied, notReady, facesChanged, linkLost
}

/// The questions on Home.
enum FaceIDQuestion: Equatable {
    case turnOn, turnOff, allowInSettings
}

/// Face ID in Android, as the screens see it. Off and absent until a release
/// that carries the sensor says otherwise (`offered`).
struct FaceIDState: Equatable {
    /// The Android release this copy carries has the fingerprint sensor.
    var offered = false
    /// What the device has; nil where it has neither, and then there is no switch.
    var biometry: HostBiometry?
    var availability = FaceIDAvailability.ready
    /// The person's choice for this virtual machine.
    var on = false
    /// A fingerprint was added in Android while the switch was on.
    var added = false
    /// The last scan found the device's faces or fingers changed.
    var facesChanged = false
    var asking: FaceIDQuestion?
    var request: FaceIDRequest?
    var failure: FaceIDFailure?
    /// A hardware keyboard or a game controller is connected: the control shows
    /// the key or the button that answers too.
    var keyboard = false
    var controller = false
    /// The connection to Android's sensor ended in this run.
    var linkLost = false

    var name: String { (biometry ?? .faceID).name }
    var symbol: String { (biometry ?? .faceID).symbol }
}

// MARK: The check

/// What iOS answered.
enum FaceIDCheckResult: Equatable {
    case matched, notRecognized, cancelled, lockedOut, denied, notReady
    /// The pairing could not be read now: the control is as it was, with nothing said, for the next tap.
    case retry
}

/// The one place that asks iOS: a fresh context for every tap, no reuse of an
/// earlier unlock and no passcode instead.
@MainActor
protocol FaceIDChecking: AnyObject {
    /// One check for the showing `shown` of the request, which the person's act named.
    func check(reason: String, shown: Int) async -> FaceIDCheckResult
}

final class SystemFaceIDCheck: FaceIDChecking {
    func check(reason: String, shown: Int) async -> FaceIDCheckResult {
        let context = LAContext()
        context.localizedFallbackTitle = ""
        context.touchIDAuthenticationAllowableReuseDuration = 0
        defer { context.invalidate() }
        do {
            try await context.evaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, localizedReason: reason)
            return .matched
        } catch let error as LAError {
            return Self.result(error.code, biometry: context.biometryType)
        } catch {
            return .cancelled
        }
    }

    static func result(_ code: LAError.Code, biometry: LABiometryType) -> FaceIDCheckResult {
        switch code {
        case .authenticationFailed: .notRecognized
        case .biometryLockout: .lockedOut
        // iOS reports a refused permission as unavailable while it still names the hardware.
        case .biometryNotAvailable: biometry == .none ? .notReady : .denied
        case .biometryNotEnrolled, .passcodeNotSet, .biometryDisconnected, .biometryNotPaired: .notReady
        default: .cancelled
        }
    }

    /// What the device has and whether the switch can be turned on.
    static func availability() -> (HostBiometry?, FaceIDAvailability) {
        let context = LAContext()
        var error: NSError?
        let ready = context.canEvaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, error: &error)
        let biometry: HostBiometry? =
            switch context.biometryType {
            case .faceID: .faceID
            case .touchID: .touchID
            default: nil
            }
        return (biometry, availability(canEvaluate: ready, error: (error as? LAError)?.code, biometry: biometry))
    }

    /// What `canEvaluatePolicy` said, as the switch's availability. A lockout is temporary and affects matching
    /// only (`result`): the faces or fingers are enrolled, so the switch may be turned on.
    static func availability(canEvaluate: Bool, error: LAError.Code?, biometry: HostBiometry?) -> FaceIDAvailability {
        guard !canEvaluate else { return .ready }
        switch error {
        case .biometryLockout?: return .ready
        case .passcodeNotSet?: return .noPasscode
        case .biometryNotEnrolled?: return .notEnrolled
        case .biometryNotAvailable?: return biometry == nil ? .notEnrolled : .denied
        default: return .notEnrolled
        }
    }
}

// MARK: The model

extension AppModel {
    /// Home and Settings show the switch: the release has the sensor and the
    /// device has Face ID or Touch ID.
    var faceIDRowShown: Bool { guest != nil && faceID.offered && faceID.biometry != nil }

    /// The switch is shown and this install can use it, which the notes about it ask (`WhatsNewFeature.faceID`):
    /// its row does not say that the install cannot pair (`FaceIDAvailability.install`, Andarium inside
    /// another app).
    var offersFaceID: Bool { faceIDRowShown && faceID.availability != .install }

    /// The switch, as the person turns it. On asks first, in a sheet that says
    /// what it means; off asks too, because apps that used it may sign the
    /// person out.
    func setFaceID(_ on: Bool) {
        guard faceIDRowShown else { return }
        refreshFaceIDAvailability()
        if on {
            guard !faceID.on else { return }
            switch faceID.availability {
            case .ready: faceID.asking = .turnOn
            case .denied: faceID.asking = .allowInSettings
            case .noPasscode, .notEnrolled, .install: return
            }
        } else {
            guard faceID.on else { return }
            faceID.asking = .turnOff
        }
    }

    /// Turn On on the sheet: the switch is on and the sheet closes; the note
    /// under the switch says what to do next in Android.
    func confirmFaceIDOn() {
        guard chooseFaceID(true) else { return }
        faceID.facesChanged = false
    }

    func confirmFaceIDOff() {
        chooseFaceID(false)
    }

    /// The choice is saved before it is published, so that what the switch shows is what the file says (a failed
    /// save tells the person and changes nothing), and only while Android is stopped: a run's consent is the one it
    /// began with. A model with nothing to write to (a preview) holds it.
    @discardableResult
    private func chooseFaceID(_ on: Bool) -> Bool {
        faceID.asking = nil
        switch phase {
        case .booting, .running: return false
        case .home, .failed: break
        }
        guard var candidate = guest else { return false }
        candidate.faceID = on
        if driver != nil, !persist(candidate) { return false }
        guest?.faceID = on
        faceID.on = on
        return true
    }

    func cancelFaceIDQuestion() {
        faceID.asking = nil
    }

    // MARK: Requests

    /// Android asks: the control shows, and VoiceOver says so. Nothing asks iOS
    /// before the person taps. `shown` names this showing.
    func faceIDRequestArrived(_ kind: FaceIDRequest.Kind, shown: Int = 0) {
        faceIDRequestNumber += 1
        faceID.failure = nil
        faceIDFailureExpiry?.cancel()
        faceID.request = FaceIDRequest(id: faceIDRequestNumber, kind: kind, shown: shown)
        session.closeSideKeys()
        VoiceOver.announce(kind == .scan ? FaceIDWords.scanTitle : FaceIDWords.setupTitle)
    }

    /// Android asks again after a miss: the control that said so stays, and the next act is for this try. A tap
    /// made on the earlier try has been refused, so the control is back to saying "not recognized".
    func faceIDRequestContinued(shown: Int) {
        guard var request = faceID.request else { return }
        request.shown = shown
        request.stage = .notRecognized
        faceID.request = request
    }

    /// The showing a tap can be made for now: the control that is up and takes a tap (not while iOS's sheet is up),
    /// nil where there is none. A key or a button that claims the tap names it when it is pressed.
    var faceIDTapShown: Int? {
        guard let request = faceID.request, request.stage != .checking else { return nil }
        return request.shown
    }

    /// The person's tap (or key, or button) on the control: one check of iOS. `expected` is the showing of the control
    /// the person pressed: the banner that was drawn, the claim a key or a controller's Home made. Nothing looks
    /// the control up when the press is handled, so that whatever happened before it ran (Android withdrew the
    /// request and asked another) cannot move the press to another request.
    func useFaceID(expected: Int) {
        guard var request = faceID.request, request.stage != .checking, request.shown == expected else { return }
        request.stage = .checking
        faceID.request = request
        let checker = faceIDChecker
        let number = request.id
        let shown = request.shown
        Task { @MainActor in
            let result = await checker.check(reason: FaceIDWords.reason, shown: shown)
            self.faceIDChecked(result, request: number, shown: shown)
        }
    }

    /// What iOS answered, for the request and the showing it was asked for.
    func faceIDChecked(_ result: FaceIDCheckResult, request number: Int, shown: Int) {
        guard let request = faceID.request, request.id == number, request.shown == shown else { return }
        switch result {
        case .matched:
            if request.kind == .setup {
                faceID.added = true
                faceID.facesChanged = false
            }
            faceID.request = nil
        case .notRecognized:
            faceID.request?.stage = .notRecognized
            VoiceOver.announce(FaceIDWords.notRecognized)
        case .cancelled:
            faceID.request = nil
        case .retry:
            faceID.request?.stage = .waiting
        case .lockedOut: fail(.lockedOut)
        case .denied: fail(.denied)
        case .notReady: fail(.notReady)
        }
    }

    /// The person closed the control, the one of the showing `expected`: Android hears that the scan was
    /// cancelled. A close of a control that has gone, as another request came, is nobody's.
    func cancelFaceIDRequest(expected: Int) {
        guard let request = faceID.request, request.shown == expected else { return }
        (faceIDChecker as? FaceIDLinking)?.personCancelled(shown: expected)
        faceID.request = nil
    }

    /// The person touched Android's screen: a scan it asks for from here on is shown.
    func faceIDPersonActed() {
        (faceIDChecker as? FaceIDLinking)?.personActed()
    }

    /// The person pressed Power, which asks Android's lock screen again: a scan that was kept after
    /// a close is shown.
    func faceIDPersonAsksAgain() {
        (faceIDChecker as? FaceIDLinking)?.personAsksAgain()
    }

    /// Android stopped asking (the PIN, the app, its own minute): the control goes.
    func faceIDRequestEnded() {
        faceID.request = nil
    }

    /// The scan's check found other faces or fingers than the setup's.
    func faceIDFacesChanged() {
        faceID.facesChanged = true
        fail(.facesChanged)
    }

    /// The connection to Android's sensor ended: no scan until Android restarts.
    func faceIDLinkLost() {
        faceID.linkLost = true
        fail(.linkLost)
    }

    func dismissFaceIDFailure() {
        faceIDFailureExpiry?.cancel()
        faceIDFailureExpiry = nil
        faceID.failure = nil
    }

    /// How long a failure stays when nothing touches it, never while VoiceOver
    /// or Switch Control runs.
    static let faceIDFailureLinger = Duration.seconds(10)

    private func fail(_ failure: FaceIDFailure) {
        faceID.request = nil
        faceID.failure = failure
        VoiceOver.announce(FaceIDNotice.words(failure, state: faceID, device: host.name).title)
        faceIDFailureExpiry?.cancel()
        faceIDFailureExpiry = nil
        guard !voiceOverRunning(), !switchControlRunning() else { return }
        faceIDFailureExpiry = Task { [weak self] in
            try? await Task.sleep(for: Self.faceIDFailureLinger)
            guard !Task.isCancelled else { return }
            self?.faceID.failure = nil
        }
    }
}
