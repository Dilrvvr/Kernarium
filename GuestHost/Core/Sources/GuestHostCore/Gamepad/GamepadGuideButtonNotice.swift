// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Observation

/// What iOS does with a controller's Home (Guide) button while the application
/// is in front. The person chooses it in Settings (iOS 27), and where iOS keeps
/// the button, the application's claim on it is ignored.
public enum GamepadGuideButtonOwner: Equatable, Sendable {
    case system
    case application
    /// The setting could not be read.
    case unknown
}

/// iOS's setting for the button (`GCControllerHomeButtonSettingsManager`), or a
/// stand-in for it.
@MainActor public protocol GamepadGuideButtonSettings: AnyObject {
    /// What iOS does now. Read only while a controller is connected.
    var owner: GamepadGuideButtonOwner { get }
    /// Called when the setting changed.
    var changed: (@MainActor () -> Void)? { get set }
    /// Opens the page of Settings where the person chooses.
    func openSettings()
}

/// What tells one controller from another, iOS giving no lasting identifier.
public struct GamepadControllerKind: Hashable, Sendable {
    public var name: String
    public var category: String

    public init(name: String, category: String) {
        self.name = name
        self.category = category
    }

    fileprivate var key: String { "\(category)/\(name)" }
}

/// The notice that iOS keeps the Guide button of a connected controller, with
/// the way to the page of Settings that gives it to the application. Each kind
/// of controller is told once, in each `scope` (a virtual machine), and not
/// again once the person saw the notice or changed the setting.
@MainActor @Observable public final class GamepadGuideButtonNotice {
    public private(set) var isShowing = false

    @ObservationIgnored private let settings: any GamepadGuideButtonSettings
    @ObservationIgnored private let defaults: UserDefaults
    @ObservationIgnored private let storedKey: String
    @ObservationIgnored private var connected: [GamepadControllerKind] = []
    @ObservationIgnored private var owner = GamepadGuideButtonOwner.unknown
    /// The notice that is up has been on the screen.
    @ObservationIgnored private var seen = false

    public init(settings: any GamepadGuideButtonSettings, defaults: UserDefaults = .standard, scope: String? = nil) {
        self.settings = settings
        self.defaults = defaults
        storedKey = Self.key(scope: scope)
        settings.changed = { [weak self] in self?.refresh() }
    }

    /// Forgets what a scope that no longer exists was told.
    public nonisolated static func forget(scope: String, defaults: UserDefaults = .standard) {
        defaults.removeObject(forKey: key(scope: scope))
    }

    private nonisolated static func key(scope: String?) -> String {
        "gamepad-guide-button-told" + (scope.map { ".\($0)" } ?? "")
    }

    /// The controllers that are connected now.
    public func controllersChanged(_ kinds: [GamepadControllerKind]) {
        connected = kinds
        refresh()
    }

    /// Reads the setting again: it changed, or the application came to the front.
    public func refresh() {
        guard !connected.isEmpty else {
            hide()
            owner = .unknown
            return
        }
        let before = owner
        owner = settings.owner
        guard owner == .system else {
            // The person changed it: there is nothing left to tell.
            if before == .system, owner == .application { remember(connected) }
            hide()
            return
        }
        if seen {
            // What is up covers a controller that joined meanwhile.
            remember(connected)
        } else {
            // Not on the screen yet: a controller that left takes its share with it.
            isShowing = connected.contains { !told.contains($0.key) }
        }
    }

    /// The notice is on the screen.
    public func shown() {
        guard isShowing else { return }
        seen = true
        remember(connected)
    }

    public func dismiss() {
        remember(connected)
        hide()
    }

    public func openSettings() {
        dismiss()
        settings.openSettings()
    }

    private func hide() {
        isShowing = false
        seen = false
    }

    private var told: Set<String> { Set(defaults.stringArray(forKey: storedKey) ?? []) }

    private func remember(_ kinds: [GamepadControllerKind]) {
        defaults.set(told.union(kinds.map(\.key)).sorted(), forKey: storedKey)
    }
}
