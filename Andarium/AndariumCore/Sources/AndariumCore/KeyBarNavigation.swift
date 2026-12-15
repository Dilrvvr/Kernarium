// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Android's navigation while the key bar shows. Android's own navigation bar would sit under
/// the bar's keys and answer to touches the keys already answer, so the first time the bar
/// shows in a run Andarium chooses gesture navigation and takes the person's own choice back
/// when it can: at the next start that has no bar if the run ended without it (a power-off from
/// Android's menu, a crash, a kill), and before a stop that the host makes itself. Android keeps
/// the choice across a restart, so the record that says what to take back is stored with the
/// guest (`Guest.keyBarNavigation`) before anything changes.
public enum KeyBarNavigation {
    static let prefix = "com.android.internal.systemui.navbar."
    /// The overlay that selects gesture navigation.
    public static let gestural = prefix + "gestural"

    /// What the host asks Android, and how it changes it.
    public static let readCommand = "cmd overlay list android"
    public static let enterCommand = "cmd overlay enable-exclusive --category " + gestural

    /// The navigation overlay that is enabled in `cmd overlay list android`'s answer, or nil
    /// where none is (Android's own default, three buttons). The answer lists overlays in
    /// priority order and the last enabled one wins. Gesture navigation's sensitivity variants
    /// count as gesture navigation.
    static func enabled(in list: String) -> String? {
        var found: String?
        for line in list.split(whereSeparator: \.isNewline) {
            let words = line.split(whereSeparator: \.isWhitespace)
            guard words.count == 2, words[0] == "[x]", words[1].hasPrefix(prefix) else { continue }
            let name = String(words[1])
            if isMode(name) { found = name }
        }
        return found
    }

    private static func isMode(_ name: String) -> Bool {
        let rest = name.dropFirst(prefix.count)
        if rest == "threebutton" || rest == "twobutton" { return true }
        return rest == "gestural"
            || (rest.hasPrefix("gestural_")
                && rest.dropFirst("gestural_".count).allSatisfy { $0.isLowercase || $0 == "_" })
    }

    /// Whether the answer says gesture navigation is in force.
    static func isGestural(_ list: String) -> Bool { enabled(in: list)?.hasPrefix(gestural) == true }

    /// What the guest remembers while Andarium's choice stands: the overlay that was enabled
    /// before it (nil: none, Android's default).
    public struct Record: Equatable, Codable, Sendable {
        public var previous: String?

        public init(previous: String?) { self.previous = previous }

        /// A stored name that is no navigation overlay but gesture navigation's own is none,
        /// so that a record never carries a command's argument of another kind.
        public init(from decoder: Decoder) throws {
            let values = try decoder.container(keyedBy: CodingKeys.self)
            let name = (try? values.decodeIfPresent(String.self, forKey: .previous)) ?? nil
            previous = name.flatMap {
                KeyBarNavigation.isMode($0) && !$0.hasPrefix(KeyBarNavigation.gestural) ? $0 : nil
            }
        }

        private enum CodingKeys: String, CodingKey { case previous }

        /// The command that takes the choice back.
        var restoreCommand: String {
            guard let previous else { return "cmd overlay disable " + KeyBarNavigation.gestural }
            return "cmd overlay enable-exclusive --category " + previous
        }

        /// Whether `list` shows what the record asks for.
        func isRestored(in list: String) -> Bool { KeyBarNavigation.enabled(in: list) == previous }
    }

    /// What one call did.
    public enum Outcome: Equatable, Sendable {
        /// Nothing was needed: gesture navigation was the person's own choice, or the person
        /// had changed it since, or nothing was recorded.
        case unchanged
        /// Gesture navigation is in force, and the record names what it replaced.
        case entered
        /// The person's choice is back and the record is gone.
        case restored
        /// Android did not answer or did not take it: what was recorded stays recorded.
        case failed
    }
}

/// Chooses gesture navigation for a run's bar and takes the person's choice back, one command
/// at a time. It holds nothing: the record is the guest's.
@MainActor
public struct KeyBarNavigationControl {
    public typealias Shell = @Sendable (String, Duration) async throws -> String

    private let shell: Shell
    private let limit: Duration
    private let load: () -> KeyBarNavigation.Record?
    /// Stores the record, then answers whether it is stored: nothing changes in Android before it is.
    private let store: (KeyBarNavigation.Record?) -> Bool

    public init(
        limit: Duration = .seconds(5),
        shell: @escaping Shell,
        load: @escaping () -> KeyBarNavigation.Record?,
        store: @escaping (KeyBarNavigation.Record?) -> Bool
    ) {
        self.limit = limit
        self.shell = shell
        self.load = load
        self.store = store
    }

    private func list() async -> String? {
        try? await shell(KeyBarNavigation.readCommand, limit)
    }

    /// The first time the bar shows in a run. Records what Android had and chooses gesture
    /// navigation; leaves it alone where gesture navigation is already in force.
    public func enter() async -> KeyBarNavigation.Outcome {
        guard let before = await list() else { return .failed }
        if KeyBarNavigation.isGestural(before) {
            // The person's own choice, or ours kept from a run that ended without taking it back.
            return load() == nil ? .unchanged : .entered
        }
        // A record over a navigation that is not gestural: the person changed it since.
        let record = KeyBarNavigation.Record(previous: KeyBarNavigation.enabled(in: before))
        guard store(record) else { return .failed }
        _ = try? await shell(KeyBarNavigation.enterCommand, limit)
        if let after = await list(), KeyBarNavigation.isGestural(after) { return .entered }
        // It did not take: nothing of ours stands. A failed clear leaves a record that a
        // later restore finds not gestural and drops.
        _ = store(nil)
        return .failed
    }

    /// Takes the person's choice back, and the record with it. The person's own later change
    /// is not undone: where gesture navigation is no longer in force the record is dropped.
    public func restore() async -> KeyBarNavigation.Outcome {
        guard let record = load() else { return .unchanged }
        guard let before = await list() else { return .failed }
        guard KeyBarNavigation.isGestural(before) else {
            return store(nil) ? .unchanged : .failed
        }
        _ = try? await shell(record.restoreCommand, limit)
        guard let after = await list(), record.isRestored(in: after) else { return .failed }
        return store(nil) ? .restored : .failed
    }

    /// Whether a record stands: Andarium's choice may be in force.
    public var recorded: Bool { load() != nil }
}
