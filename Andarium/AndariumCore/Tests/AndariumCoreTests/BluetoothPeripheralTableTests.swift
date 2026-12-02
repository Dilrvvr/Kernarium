// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The peripherals the Live radio keeps: bounded, never replaced while used, replaced when the system made a new object,
/// and gone with the system's invalidation.
struct BluetoothPeripheralTableTests {
    private final class Peripheral {
        var busy = false
    }

    private func key(_ number: UInt8) -> PeerKey { PeerKey(bytes: [number]) }
    private let idle: (PeerKey, Peripheral) -> Bool = { _, peripheral in !peripheral.busy }

    @Test func aKeptObjectIsFoundAndTheSameObjectAgainIsKept() {
        var table = PeripheralTable<Peripheral>()
        let one = Peripheral()
        #expect(table.remember(one, for: key(1), at: 1, limit: 4, isIdle: idle).kept)
        #expect(table.remember(one, for: key(1), at: 2, limit: 4, isIdle: idle).dropped.isEmpty)
        #expect(table.object(for: key(1)) === one)
        #expect(table.count == 1)
    }

    @Test func aNewObjectUnderAKeyReplacesTheOldOneWhenNothingUsesIt() {
        var table = PeripheralTable<Peripheral>()
        let old = Peripheral()
        let new = Peripheral()
        _ = table.remember(old, for: key(1), at: 1, limit: 4, isIdle: idle)
        let result = table.remember(new, for: key(1), at: 2, limit: 4, isIdle: idle)
        #expect(result.kept)
        #expect(result.dropped.count == 1)
        #expect(result.dropped.first?.object === old)
        #expect(table.object(for: key(1)) === new)
        #expect(table.replaced == 1)
    }

    @Test func aNewObjectUnderAKeyIsNotKeptWhileTheOldOneIsUsed() {
        var table = PeripheralTable<Peripheral>()
        let old = Peripheral()
        old.busy = true
        _ = table.remember(old, for: key(1), at: 1, limit: 4, isIdle: idle)
        let result = table.remember(Peripheral(), for: key(1), at: 2, limit: 4, isIdle: idle)
        #expect(!result.kept)
        #expect(result.dropped.isEmpty)
        #expect(table.object(for: key(1)) === old)
    }

    @Test func theLimitTakesTheOldestIdleEntryAndRefusesWhenNoneIsIdle() {
        var table = PeripheralTable<Peripheral>()
        let objects = (1...3).map { _ in Peripheral() }
        for (index, object) in objects.enumerated() {
            _ = table.remember(object, for: key(UInt8(index + 1)), at: UInt64(index), limit: 3, isIdle: idle)
        }
        // The oldest is in use: the next oldest goes.
        objects[0].busy = true
        let fourth = Peripheral()
        let result = table.remember(fourth, for: key(4), at: 10, limit: 3, isIdle: idle)
        #expect(result.kept)
        #expect(result.dropped.first?.key == key(2))
        #expect(table.object(for: key(2)) == nil)
        #expect(table.count == 3)
        #expect(table.evicted == 1)
        // All in use: the newcomer is not kept, and nothing leaves.
        for key in table.keys { table.object(for: key)?.busy = true }
        let refused = table.remember(Peripheral(), for: key(5), at: 11, limit: 3, isIdle: idle)
        #expect(!refused.kept)
        #expect(refused.dropped.isEmpty)
        #expect(table.count == 3)
    }

    /// What the radio does when the manager's state falls below powered off: every object it kept is the system's
    /// invalid one, and none of them is found, or passed to a connect, again.
    @Test func removeAllGivesBackEveryObjectAndLeavesNoneToBeFound() {
        var table = PeripheralTable<Peripheral>()
        let objects = (1...5).map { _ in Peripheral() }
        for (index, object) in objects.enumerated() {
            _ = table.remember(object, for: key(UInt8(index + 1)), at: 0, limit: 8, isIdle: idle)
        }
        let given = table.removeAll()
        #expect(given.count == 5)
        #expect(Set(given.map { ObjectIdentifier($0.object) }) == Set(objects.map { ObjectIdentifier($0) }))
        #expect(table.count == 0)
        for number in 1...5 { #expect(table.object(for: key(UInt8(number))) == nil) }
        // A fresh object for a key it had is kept as new, with nothing to drop.
        let fresh = Peripheral()
        let result = table.remember(fresh, for: key(1), at: 1, limit: 8, isIdle: idle)
        #expect(result.kept && result.dropped.isEmpty)
        #expect(table.object(for: key(1)) === fresh)
    }

    @Test func aCancelIsMadeOnTheObjectTheCallbackNamedEvenWhenANewerOneIsKept() {
        var table = PeripheralTable<Peripheral>()
        let old = Peripheral()
        let new = Peripheral()
        _ = table.remember(old, for: key(1), at: 1, limit: 4, isIdle: idle)
        _ = table.remember(new, for: key(1), at: 2, limit: 4, isIdle: idle)
        #expect(table.object(for: key(1)) === new)
        // A connection of the old object arrives with nobody to want it: it is ended on the object it stands on.
        #expect(table.cancelTarget(for: key(1), callback: old) === old)
        // A cancel the bridge asked for names no callback: the kept object.
        #expect(table.cancelTarget(for: key(1), callback: nil) === new)
        // A peripheral the radio keeps none of is ended on the callback's.
        #expect(table.cancelTarget(for: key(2), callback: old) === old)
        #expect(table.cancelTarget(for: key(2), callback: nil) == nil)
    }
}
