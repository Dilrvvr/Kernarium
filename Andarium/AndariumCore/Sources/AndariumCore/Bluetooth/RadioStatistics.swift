// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the Core Bluetooth radio found out about Core Bluetooth itself, as numbers and classes only (never an
/// identifier, an address, a name, a UUID or a value): the facts the design leaves open until a device shows them.
public struct RadioFacts: Equatable, Sendable {
    /// A central manager was created in this boot (the guest used Bluetooth), and what `CBManager.authorization`
    /// said at that moment.
    public var managerCreated = false
    public var authorizationAtCreation: BluetoothAuthorization?
    /// The most the radio writes in one operation, with and without response, at `didConnect` and after the first
    /// discovery: the smallest and the largest seen, and how often it grew between the two.
    public var writeLengthSmallest: Int?
    public var writeLengthLargest: Int?
    public var writeLengthGrew = 0
    /// Descriptor values by the type Core Bluetooth gave them.
    public var descriptorValuesString = 0
    public var descriptorValuesNumber = 0
    public var descriptorValuesData = 0
    public var descriptorValuesOther = 0
    /// Advertisements mapped, and the fields and entries left out of them for their bounds.
    public var advertisementsMapped = 0
    public var advertisementFieldsOmitted = 0
    /// Peripherals the radio kept in sight, and sightings it evicted.
    public var peripheralsEvicted = 0
    /// Connects that found no peripheral to connect to.
    public var connectsWithoutPeripheral = 0

    public init() {}
}

/// Everything the session's radio reports for the bug report: the attribution (4.2), the attribute ids (4.3), the
/// discovery chains, and the facts about Core Bluetooth.
public struct RadioStatistics: Equatable, Sendable {
    /// iOS's own power state, as the radio last said it.
    public var power = RadioPower.unknown
    public var facts = RadioFacts()
    public var attribution = RadioAttributionCounters()
    public var attributes = RadioAttributeCounters()
    public var chains = DiscoveryChainCounters()

    public init() {}
}

extension DiscoveryChainCounters {
    /// The counters of a chain that ended, added to the radio's running totals.
    public mutating func add(_ other: DiscoveryChainCounters) {
        servicesOmitted += other.servicesOmitted
        characteristicsOmitted += other.characteristicsOmitted
        descriptorsOmitted += other.descriptorsOmitted
        includesOmitted += other.includesOmitted
        unsolicited += other.unsolicited
        chainsFinished += other.chainsFinished
        chainsFailed += other.chainsFailed
    }
}

/// The radio the session owns: a `BluetoothRadio` that can be released at the end of a boot, whose own deadlines the
/// session's timer serves, and that says when it spoke on its own so the session can flush and set its timer. Core
/// Bluetooth's radio is one; the tests wrap `ScriptedRadio`.
public protocol BluetoothSessionRadio: BluetoothRadio {
    /// Who hears the radio's events (the gate); weak.
    var events: (any BluetoothRadioEvents)? { get set }
    /// Called on the session's queue after the radio handled a callback of its own, outside every call of the bridge.
    var activity: (() -> Void)? { get set }
    var nextDeadline: UInt64? { get }
    func tick()
    /// Stops the scan, ends every connection and pending connect the radio made, drops its delegates and its
    /// manager. Nothing is reported after it.
    /// (Not `release`: a Core Bluetooth radio is an `NSObject`, whose own `release` is that name.)
    func releaseRadio()
    var statistics: RadioStatistics { get }
}
