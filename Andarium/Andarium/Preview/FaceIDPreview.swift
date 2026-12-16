// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// The preview's states of Face ID in Android: Home's switch in each state of
/// the device, the questions before it turns on and off, Settings during a run,
/// and the control while Android asks, over mock Android screens, with every
/// way a scan can end. Requests come from a fake source here, never from
/// Android, and the check answers from a script unless `-systemFaceID YES`
/// asks iOS itself. The variants drawn for the owner follow launch arguments:
/// `-faceIDMoment banner|pill|tab`, `-faceIDPlace security|capabilities`,
/// `-faceIDConsent alert|sheet`; `-biometry touchID` draws a device with
/// Touch ID, `-faceIDKeyboard YES` and `-faceIDController YES` connect one,
/// `-faceIDTurn left|right` holds an iPhone sideways, `-faceIDLandscape YES`
/// an iPad, and `-faceIDRoot NO`
/// leaves the root switch out. Every other screen is what it was without the
/// feature.
@MainActor
enum FaceIDPreview {
    /// Home's screens, which scroll to the switch.
    static var scrollTargets: [String: String] {
        configure()
        let target = FaceIDDesign.place == .capabilities ? "capabilities" : "security"
        return Dictionary(uniqueKeysWithValues: homeScreens.map { ($0, target) })
    }

    private static let homeScreens = [
        "home-faceid", "home-faceid-on", "home-faceid-added", "home-faceid-no-passcode",
        "home-faceid-not-enrolled", "home-faceid-denied", "home-faceid-install", "home-faceid-turn-on",
        "home-faceid-next", "home-faceid-turn-off", "home-faceid-allow", "home-faceid-changed",
    ]

    /// The Android screen under a session screen.
    static private(set) var androidScreen: FaceIDAndroidScreen?

    static func handles(_ screen: String) -> Bool {
        screen.hasPrefix("home-faceid") || screen.hasPrefix("session-faceid") || screen.hasPrefix("settings-faceid")
    }

    /// The variants, read on every launch so that one build draws them all.
    static func configure() {
        let defaults = UserDefaults.standard
        if let moment = defaults.string(forKey: "faceIDMoment").flatMap(FaceIDDesign.Moment.init) {
            FaceIDDesign.moment = moment
        }
        if let place = defaults.string(forKey: "faceIDPlace").flatMap(FaceIDDesign.Place.init) {
            FaceIDDesign.place = place
        }
        if let consent = defaults.string(forKey: "faceIDConsent").flatMap(FaceIDDesign.Consent.init) {
            FaceIDDesign.consent = consent
        }
    }

    static func apply(screen: String, to model: AppModel) {
        configure()
        guard handles(screen) else { return }
        let defaults = UserDefaults.standard
        model.rootAvailable = defaults.string(forKey: "faceIDRoot") != "NO"
        model.faceID.offered = true
        model.faceID.biometry = defaults.string(forKey: "biometry") == "touchID" ? .touchID : .faceID
        model.faceID.keyboard = defaults.bool(forKey: "faceIDKeyboard")
        model.faceID.controller = defaults.bool(forKey: "faceIDController")
        model.faceID.turn =
            switch defaults.string(forKey: "faceIDTurn") {
            case "left": .left
            case "right": .right
            default: .upright
            }
        if !defaults.bool(forKey: "systemFaceID") {
            model.faceIDChecker = ScriptedFaceIDCheck(
                results: (defaults.string(forKey: "faceIDResults") ?? "")
                    .split(separator: ",").compactMap { ScriptedFaceIDCheck.result(named: String($0)) })
        }
        // `-faceIDLandscape YES` turns an iPad sideways, as a person holding it so would.
        if defaults.bool(forKey: "faceIDLandscape") {
            later(300) {
                let scene = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }.first
                scene?.requestGeometryUpdate(.iOS(interfaceOrientations: .landscapeRight))
            }
        }
        if screen.hasPrefix("home-faceid") {
            home(screen, model: model)
        } else if screen.hasPrefix("settings-faceid") {
            model.faceID.on = true
            model.faceID.added = true
            model.faceID.linkLost = screen == "settings-faceid-lost"
            // Settings as it is today, at the place where the section goes.
            let before = screen == "settings-faceid-before"
            model.faceID.offered = !before
            model.sessionPreset = SessionPreset(
                settings: true, settingsLarge: true, settingsScroll: before ? "background" : "security")
            model.phase = .running(.normal)
        } else {
            session(screen, model: model)
        }
    }

    /// Asked once the screen is up, as a tap asks: a question asked in the
    /// first frame is presented before the window has its scene.
    private static func later(_ milliseconds: Int = 1800, _ work: @escaping @MainActor () -> Void) {
        Task { @MainActor in
            try? await Task.sleep(for: .milliseconds(milliseconds))
            work()
        }
    }

    private static func home(_ screen: String, model: AppModel) {
        switch screen {
        case "home-faceid-on":
            model.faceID.on = true
        case "home-faceid-added":
            model.faceID.on = true
            model.faceID.added = true
        case "home-faceid-no-passcode":
            model.faceID.availability = .noPasscode
        case "home-faceid-not-enrolled":
            model.faceID.availability = .notEnrolled
        case "home-faceid-denied":
            model.faceID.availability = .denied
        case "home-faceid-install":
            model.faceID.availability = .install
        case "home-faceid-turn-on":
            later { model.setFaceID(true) }
        case "home-faceid-next":
            later {
                model.faceID.on = true
                model.faceID.asking = .nextSteps
            }
        case "home-faceid-turn-off":
            model.faceID.on = true
            model.faceID.added = true
            later { model.setFaceID(false) }
        case "home-faceid-allow":
            model.faceID.availability = .denied
            later { model.setFaceID(true) }
        case "home-faceid-changed":
            model.faceID.on = true
            model.faceID.added = true
            model.faceID.facesChanged = true
        default:
            break
        }
    }

    private static func session(_ screen: String, model: AppModel) {
        model.faceID.on = true
        model.faceID.added = true
        model.sessionPreset = SessionPreset(guestScreen: .home)
        model.phase = .running(.normal)
        let name = screen.replacingOccurrences(of: "session-faceid-", with: "")
        androidScreen =
            switch name {
            case "lock", "changed", "cancelled-lock": .lock
            case "pin": .pin
            case "setup", "setup-done": .setup
            default: model.faceID.turn == .upright ? .app : .game
            }
        let kind: FaceIDRequest.Kind = androidScreen == .setup ? .setup : .scan
        if screen == "session-faceid-setup" { model.faceID.added = false }
        // The request arrives once the session is up, as Android's would.
        later(1000) {
            model.faceIDRequestArrived(kind)
            guard let number = model.faceID.request?.id else { return }
            switch name {
            case "checking": model.faceID.request?.stage = .checking
            case "miss": model.faceID.request?.stage = .notRecognized
            case "lockout": model.faceIDChecked(.lockedOut, request: number)
            case "denied": model.faceIDChecked(.denied, request: number)
            case "not-ready": model.faceIDChecked(.notReady, request: number)
            case "changed": model.faceIDFacesChanged()
            case "lost": model.faceIDLinkLost()
            default: break
            }
        }
    }
}

/// The check of the preview: each tap answers the next result of the script
/// after a moment, and a match once the script has run out.
final class ScriptedFaceIDCheck: FaceIDChecking {
    private var results: [FaceIDCheckResult]

    init(results: [FaceIDCheckResult]) {
        self.results = results
    }

    static func result(named name: String) -> FaceIDCheckResult? {
        switch name {
        case "matched": .matched
        case "notRecognized": .notRecognized
        case "cancelled": .cancelled
        case "lockedOut": .lockedOut
        case "denied": .denied
        case "notReady": .notReady
        default: nil
        }
    }

    func check(reason: String) async -> FaceIDCheckResult {
        try? await Task.sleep(for: .milliseconds(1200))
        return results.isEmpty ? .matched : results.removeFirst()
    }
}

// MARK: Android's screens

/// Mock Android screens that ask for a fingerprint, drawn after the guest's
/// own: the lock screen, its PIN, an app's prompt (a SECURE window, which
/// Android's own screenshots leave black), the same prompt in a game turned
/// sideways, and Settings adding a fingerprint.
enum FaceIDAndroidScreen {
    case lock, pin, app, game, setup

    @ViewBuilder
    var view: some View {
        switch self {
        case .lock: FaceIDMockLock()
        case .pin: FaceIDMockPIN()
        case .app: FaceIDMockApp()
        case .game: FaceIDMockGame()
        case .setup: FaceIDMockSetup()
        }
    }
}

private extension Color {
    static let androidSurface = Color(hex: 0x111416)
    static let androidCard = Color(hex: 0x252B2E)
    static let androidAccent = Color(hex: 0x9ED1D6)
    static let androidText = Color(hex: 0xC4C9CB)
}

private struct FaceIDMockWallpaper: View {
    var body: some View {
        ZStack {
            Color(hex: 0x151B20)
            LinearGradient(
                colors: [.clear, Color(hex: 0x5C8C94).opacity(0.85), Color(hex: 0x126266), Color(hex: 0x162228)],
                startPoint: UnitPoint(x: 0.9, y: 0.0), endPoint: UnitPoint(x: 0.3, y: 1.0))
        }
    }
}

private struct FaceIDMockLock: View {
    var body: some View {
        ZStack(alignment: .topLeading) {
            FaceIDMockWallpaper()
            VStack(alignment: .leading, spacing: 0) {
                AndroidStatusBar(time: "")
                Text(verbatim: "9:41")
                    .font(.system(size: 92, weight: .medium, design: .rounded))
                    .foregroundStyle(Color(hex: 0xBDEAF3))
                    .padding(.top, 36)
                Text(verbatim: "Wed, Dec 16")
                    .font(.system(size: 16, weight: .medium))
                    .foregroundStyle(.white)
                    .padding(.top, 12)
                    .padding(.leading, 4)
                Spacer()
                Image(systemName: "lock.fill")
                    .font(.system(size: 14))
                    .foregroundStyle(.white.opacity(0.7))
                    .frame(maxWidth: .infinity)
                    .padding(.bottom, 40)
            }
            .padding(.horizontal, 24)
        }
    }
}

private struct FaceIDMockPIN: View {
    private let keys = ["1", "2", "3", "4", "5", "6", "7", "8", "9", "", "0", ""]

    var body: some View {
        ZStack {
            FaceIDMockWallpaper().blur(radius: 30).overlay(Color.black.opacity(0.55))
            VStack(spacing: 0) {
                AndroidStatusBar(time: "9:41")
                Spacer(minLength: 0)
                Image(systemName: "lock.fill").font(.system(size: 22)).foregroundStyle(.white)
                Text(verbatim: "Enter your PIN")
                    .font(.system(size: 24))
                    .foregroundStyle(.white)
                    .padding(.top, 16)
                HStack(spacing: 14) {
                    ForEach(0..<2, id: \.self) { _ in Circle().fill(Color.androidAccent).frame(width: 12, height: 12) }
                }
                .frame(height: 44)
                .frame(maxWidth: 280)
                .background(Color.white.opacity(0.08), in: Capsule())
                .padding(.top, 24)
                LazyVGrid(columns: Array(repeating: GridItem(.fixed(84), spacing: 20), count: 3), spacing: 16) {
                    ForEach(keys.indices, id: \.self) { index in
                        let key = keys[index]
                        ZStack {
                            if index == 9 {
                                Image(systemName: "delete.left").font(.system(size: 22))
                            } else if index == 11 {
                                Image(systemName: "arrow.forward").font(.system(size: 22)).foregroundStyle(
                                    Color(hex: 0x00363B))
                            } else {
                                Text(verbatim: key).font(.system(size: 30))
                            }
                        }
                        .foregroundStyle(.white)
                        .frame(width: 84, height: 64)
                        .background(index == 11 ? Color.androidAccent : Color.white.opacity(0.12), in: Capsule())
                    }
                }
                .padding(.top, 36)
                Text(verbatim: "Emergency")
                    .font(.system(size: 15, weight: .medium))
                    .foregroundStyle(.white)
                    .padding(.top, 28)
                    .padding(.bottom, 40)
            }
        }
    }
}

/// An app's screen with Android's prompt over it. The app and its words are
/// made up: Android does not tell Andarium which app asks.
private struct FaceIDMockPromptSheet: View {
    var navigation = true

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            RoundedRectangle(cornerRadius: 8)
                .fill(Color(hex: 0x6B9AE8))
                .frame(width: 40, height: 40)
                .overlay(Image(systemName: "note.text").foregroundStyle(.white))
            Text(verbatim: "Unlock Notes")
                .font(.system(size: 24))
                .foregroundStyle(.white)
                .padding(.top, 16)
            Text(verbatim: "Use your fingerprint to open your notes")
                .font(.system(size: 14))
                .foregroundStyle(Color.androidText)
                .padding(.top, 6)
            Image(systemName: "touchid")
                .font(.system(size: 44, weight: .light))
                .foregroundStyle(Color.androidAccent)
                .frame(maxWidth: .infinity)
                .padding(.top, 28)
            Text(verbatim: "Touch the fingerprint sensor")
                .font(.system(size: 14))
                .foregroundStyle(Color.androidText)
                .frame(maxWidth: .infinity)
                .padding(.top, 14)
            Text(verbatim: "Cancel")
                .font(.system(size: 14, weight: .medium))
                .foregroundStyle(Color.androidAccent)
                .padding(.horizontal, 16)
                .frame(height: 40)
                .overlay(Capsule().stroke(Color.white.opacity(0.3)))
                .padding(.top, 24)
        }
        .padding(24)
        // Android draws its navigation over the sheet's foot.
        .padding(.bottom, navigation ? 48 : 0)
        .frame(maxWidth: 560, alignment: .leading)
        .background(Color(hex: 0x1D2326), in: UnevenRoundedRectangle(topLeadingRadius: 28, topTrailingRadius: 28))
    }
}

private struct FaceIDMockNotes: View {
    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            AndroidStatusBar(time: "9:41", dark: true)
            Text(verbatim: "Notes")
                .font(.system(size: 30))
                .foregroundStyle(Color(hex: 0x161D1D))
                .padding(.horizontal, 20)
                .padding(.top, 24)
            ForEach(0..<5, id: \.self) { _ in
                RoundedRectangle(cornerRadius: 14)
                    .fill(Color(hex: 0xE4E9EA))
                    .frame(height: 72)
                    .padding(.horizontal, 16)
                    .padding(.top, 12)
            }
            Spacer()
        }
        .background(Color(hex: 0xF6FAFA))
    }
}

private struct FaceIDMockApp: View {
    var body: some View {
        ZStack(alignment: .bottom) {
            FaceIDMockNotes()
            Color.black.opacity(0.5)
            FaceIDMockPromptSheet()
                .padding(.bottom, 0)
        }
        .overlay(alignment: .bottom) { AndroidNavBar().allowsHitTesting(false) }
    }
}

/// A game Android shows sideways on an iPhone held so, drawn turned in the
/// upright screen, with the prompt at the bottom as the person holds it.
private struct FaceIDMockGame: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        GeometryReader { geo in
            ZStack(alignment: .bottom) {
                LinearGradient(
                    colors: [Color(hex: 0x2A3E6B), Color(hex: 0x6B4A8C)], startPoint: .topLeading,
                    endPoint: .bottomTrailing)
                Color.black.opacity(0.5)
                FaceIDMockPromptSheet(navigation: false)
                    .frame(width: 420)
            }
            .frame(width: geo.size.height, height: geo.size.width)
            .rotationEffect(model.faceID.turn.angle)
            .position(x: geo.size.width / 2, y: geo.size.height / 2)
        }
    }
}

private struct FaceIDMockSetup: View {
    var body: some View {
        ZStack {
            Color.androidSurface
            VStack(alignment: .leading, spacing: 0) {
                AndroidStatusBar(time: "9:41")
                Image(systemName: "touchid")
                    .font(.system(size: 30))
                    .foregroundStyle(Color.androidAccent)
                    .padding(.top, 40)
                Text(verbatim: "Touch the sensor")
                    .font(.system(size: 34))
                    .foregroundStyle(.white)
                    .padding(.top, 16)
                Text(verbatim: "It\u{2019}s on the back of your phone. Use your index finger.")
                    .font(.system(size: 16))
                    .foregroundStyle(Color.androidText)
                    .padding(.top, 12)
                ZStack {
                    Circle().stroke(Color.androidCard, lineWidth: 6)
                    Circle().trim(from: 0, to: 0.25).stroke(
                        Color.androidAccent, style: StrokeStyle(lineWidth: 6, lineCap: .round)
                    )
                    .rotationEffect(.degrees(-90))
                    Image(systemName: "touchid").font(.system(size: 64, weight: .light)).foregroundStyle(
                        Color.androidAccent)
                }
                .frame(width: 150, height: 150)
                .frame(maxWidth: .infinity)
                .padding(.top, 72)
                Spacer()
            }
            .padding(.horizontal, 28)
            .frame(maxWidth: 560, alignment: .leading)
        }
        .overlay(alignment: .bottom) { AndroidNavBar().allowsHitTesting(false) }
    }
}
