// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a guest remembers of Android's screen reader: that its person asked
/// the card that offers a screen reader never to come back, which other screen
/// reader was last in use, so that the switch in Settings and the card can turn
/// it on again, and which services it has seen turned on that are no screen
/// reader, so that a reader is told from them. All of it belongs to the guest's
/// data and goes with it (`Guest.erased`).
public struct ScreenReaderChoices: Equatable, Codable, Sendable {
    /// The most components one reader is recorded with, and the most services
    /// that are recorded as no reader.
    static let maximumReaders = 8
    static let maximumNotReaders = 32

    /// Don't Ask Again on the card: no card in this guest.
    public var cardDeclined = false
    /// The components of the other screen reader last in use, whole
    /// `package/class` components (`ScreenReader.isComponent`) of one package: a
    /// reader may declare a second service of its own. Empty where the person
    /// last used TalkBack, or none.
    public var lastReaders: [String]
    /// Services seen turned on and bound without a request to explore by touch:
    /// an accessibility menu, a password manager. A service in none of them can
    /// be the reader (`ScreenReaderState.readerInUse`).
    public var notReaders: [String]

    public init(cardDeclined: Bool = false, lastReaders: [String] = [], notReaders: [String] = []) {
        self.cardDeclined = cardDeclined
        let readers = Self.readers(lastReaders)
        self.lastReaders = readers
        self.notReaders = Self.notReaders(notReaders, excluding: readers)
    }

    private enum CodingKeys: String, CodingKey {
        case cardDeclined, lastReaders, notReaders
    }

    /// A stored value of another kind is no choice: the record loads with the
    /// default for it, and a component that is not one is none.
    public init(from decoder: Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        self.init(
            cardDeclined: (try? values.decodeIfPresent(Bool.self, forKey: .cardDeclined)) ?? false,
            lastReaders: ((try? values.decodeIfPresent([String].self, forKey: .lastReaders)) ?? nil) ?? [],
            notReaders: ((try? values.decodeIfPresent([String].self, forKey: .notReaders)) ?? nil) ?? [])
    }

    private static func isOther(_ value: String) -> Bool {
        ScreenReader.isComponent(Substring(value)) && !ScreenReader.services.contains(value)
    }

    /// The components that are a reader's: valid, once each, of the package
    /// of the first.
    private static func readers(_ values: [String]) -> [String] {
        var readers: [String] = []
        for value in values where isOther(value) && !readers.contains(value) {
            if let first = readers.first, ScreenReader.package(of: first) != ScreenReader.package(of: value) { continue }
            readers.append(value)
            if readers.count == maximumReaders { break }
        }
        return readers
    }

    /// The services that are no reader: valid, once each, none a reader's, the
    /// latest seen kept where there are more than the record holds.
    private static func notReaders(_ values: [String], excluding readers: [String]) -> [String] {
        var kept: [String] = []
        for value in values where isOther(value) && !readers.contains(value) && !kept.contains(value) {
            kept.append(value)
        }
        return Array(kept.suffix(maximumNotReaders))
    }

    /// Nothing is remembered: the record a stored guest without one reads as.
    public var isEmpty: Bool { self == ScreenReaderChoices() }

    /// What the record holds once Android has been read as `state`, after it
    /// was read as `previous` (nil where nothing was read before, or a change
    /// made `state`):
    ///
    /// - TalkBack in use with no other service that could be a reader is the
    ///   reader last in use, and the other reader is forgotten, so that the
    ///   switch turns on what the person last used;
    /// - another reader in use is the one to turn on again
    ///   (`ScreenReaderState.readerInUse`), and replaces another;
    /// - a service turned on and bound without a request to explore by touch
    ///   in two readings in a row is no reader. One reading is not enough: a
    ///   reader that binds late looks like one that does not explore by touch.
    public func noticing(_ state: ScreenReaderState, previous: ScreenReaderState?) -> ScreenReaderChoices {
        var next = self
        let others = state.otherServices
        if state.talkBackIsOn, others.allSatisfy(notReaders.contains) {
            next.lastReaders = []
        } else if state.isOn {
            let inUse = state.readerInUse(recorded: lastReaders, notReaders: notReaders)
            if !inUse.isEmpty, !inUse.allSatisfy(lastReaders.contains) { next.lastReaders = inUse }
        }
        var seenNotReaders = next.notReaders
        if let previous, state.isBoundWithoutReader, previous.isBoundWithoutReader {
            let before = previous.otherServices
            seenNotReaders += others.filter { before.contains($0) && !next.lastReaders.contains($0) }
        }
        return ScreenReaderChoices(cardDeclined: cardDeclined, lastReaders: next.lastReaders, notReaders: seenNotReaders)
    }
}
