// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the application keeps about reading the device's pasteboard. The iOS setting behind it is one for the whole
/// application, and no call that reads no content says what it is, so these are what reads and writes showed. That iOS
/// has asked at all is kept apart, in a file left out of backups: a device a backup is restored to has no row for the
/// setting.
public struct ClipboardAccessPreference {
    /// What the last read showed.
    public enum State: String, Sendable {
        /// Nothing, since the switch was turned on.
        case unknown
        case allowed
        /// iOS asked the person.
        case asked
        /// Nothing came, and iOS did not ask.
        case denied

        public init(_ outcome: ClipboardSetup.Outcome) {
            switch outcome {
            case .allowed: self = .allowed
            case .asked: self = .asked
            case .denied: self = .denied
            }
        }
    }

    public static let key = "andarium.clipboard.access"
    public static let stoppedKey = "andarium.clipboard.stopped"
    public static let guideKey = "andarium.clipboard.guideOver"
    public static let ownWriteKey = "andarium.clipboard.ownWrite"
    public static let askedFileName = "clipboard-ios-has-asked"

    private let defaults: UserDefaults
    private let directory: URL?

    /// `directory` holds the file that says iOS has asked; by default Application Support.
    public init(defaults: UserDefaults = .standard, directory: URL? = nil) {
        self.defaults = defaults
        self.directory =
            directory ?? FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
    }

    /// Whether iOS has ever asked the person about a read on this device. Nothing takes it back: only then has iOS
    /// the row "Paste from Other Apps".
    public var iOSHasAsked: Bool {
        directory.map { FileManager.default.fileExists(atPath: $0.appendingPathComponent(Self.askedFileName).path) }
            ?? false
    }

    public func keepIOSHasAsked() {
        guard let directory, !iOSHasAsked else { return }
        var file = directory.appendingPathComponent(Self.askedFileName)
        do {
            try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
            try Data().write(to: file)
            var values = URLResourceValues()
            values.isExcludedFromBackup = true
            try file.setResourceValues(values)
        } catch {
            // The next read iOS asks about writes it again.
            try? FileManager.default.removeItem(at: file)
        }
    }

    public var state: State { defaults.string(forKey: Self.key).flatMap(State.init(rawValue:)) ?? .unknown }

    /// Whether a run's reads ended: the switch shows off until it is turned on again.
    public var stopped: Bool { defaults.bool(forKey: Self.stoppedKey) }

    /// Whether the person was guided or told since the switch was turned on.
    public var guideOver: Bool { defaults.bool(forKey: Self.guideKey) }

    /// The pasteboard's change count after the application last wrote to it.
    public var ownWrite: Int? { defaults.object(forKey: Self.ownWriteKey) as? Int }

    public func keep(_ state: State) {
        guard state != .unknown else {
            defaults.removeObject(forKey: Self.key)
            return
        }
        defaults.set(state.rawValue, forKey: Self.key)
    }

    public func keepStopped(_ stopped: Bool) { keep(stopped, forKey: Self.stoppedKey) }

    public func keepGuideOver(_ over: Bool) { keep(over, forKey: Self.guideKey) }

    public func keepOwnWrite(_ count: Int) { defaults.set(count, forKey: Self.ownWriteKey) }

    /// Only a true value is kept: an install that never had one keeps none.
    private func keep(_ value: Bool, forKey key: String) {
        guard value else {
            defaults.removeObject(forKey: key)
            return
        }
        defaults.set(true, forKey: key)
    }
}
