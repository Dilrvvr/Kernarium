// SPDX-License-Identifier: GPL-2.0-or-later

import CoreHaptics
import GuestHostCore
import GuestHostCoreTestSupport
import Testing
@testable import Andarium

/// The adapter builds the patterns it gives the player, without starting an engine.
struct HapticPatternTests {
    @Test func everyShapeBuildsACoreHapticsPatternWithoutAnEngine() throws {
        var built = 0
        for event in HapticShapeSamples.everyElement() {
            guard let shape = HapticShapes.shape(for: event) else { continue }
            let pattern = try shape.makePattern()
            built += 1
            #expect(pattern.duration <= shape.end + 0.05, "\(event)")
        }
        #expect(built > 100)
    }

    @Test func aPatternHasTheShapesEventsAndCurves() throws {
        let spin = try #require(HapticShapes.shape(
            for: .primitive(.spin, scale: 1, durationMilliseconds: HapticShapeSamples.primitiveDurations[.spin]!)))
        let pattern = try spin.makePattern()
        // The same through the pattern's own dictionary form.
        let dictionary = try pattern.exportDictionary()
        let list = try #require(dictionary[.pattern] as? [[CHHapticPattern.Key: Any]])
        let events = list.filter { $0[.event] != nil }
        let curves = list.filter { $0[.parameterCurve] != nil }
        #expect(events.count == 1)
        #expect(curves.count == 2)

        let double = try #require(HapticShapes.shape(
            for: .effect(.doubleClick, strength: .medium, durationMilliseconds: HapticShapeSamples.effectDurations[.doubleClick]!)))
            .makePattern()
        let doubleList = try #require(try double.exportDictionary()[.pattern] as? [[CHHapticPattern.Key: Any]])
        #expect(doubleList.filter { $0[.event] != nil }.count == 2)
        #expect(doubleList.filter { $0[.parameterCurve] != nil }.isEmpty)
    }
}
