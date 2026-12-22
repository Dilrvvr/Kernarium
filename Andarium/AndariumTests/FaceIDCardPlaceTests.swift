// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Where the card of Android's sensor stands: centred on a display taller than it is wide, and at the leading side of
/// the top, clear of Android's prompt on the other two thirds, on a wider one, however Android is turned.
@MainActor
struct FaceIDCardPlaceTests {
    @MainActor private final class Seen {
        var cards: [CGRect] = []
        var area = CGRect.zero
    }

    private func model(failure: Bool) -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.phase = .running(.normal)
        model.faceID.offered = true
        model.faceID.biometry = .faceID
        if failure {
            model.faceID.failure = .denied
        } else {
            model.faceIDRequestArrived(.scan)
        }
        return model
    }

    /// The session's notices in a display of `size`, and the card's frame and the display's once `placed` accepts them.
    private func check(
        size: CGSize, turn: AndroidTurn = .upright, rightToLeft: Bool = false, failure: Bool,
        _ placed: @escaping (_ card: CGRect, _ area: CGRect) -> Bool
    ) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let seen = Seen()
        let hud = SessionHud(stats: { EmptyView() })
            .onPreferenceChange(TouchCoverKey.self) { [seen] found in
                MainActor.assumeIsolated { seen.cards = found }
            }
            .frame(width: size.width, height: size.height)
            .onGeometryChange(for: CGRect.self) { $0.frame(in: .global) } action: { seen.area = $0 }
            .environment(\.androidTurn, turn)
            .environment(\.layoutDirection, rightToLeft ? .rightToLeft : .leftToRight)
            .dynamicTypeSize(.large)
        _ = ScreenTree.host(hud, model: model(failure: failure), in: lease)
        let fits = await ScreenTree.eventuallyTrue {
            seen.cards.count == 1 && seen.area.width > 0 && placed(seen.cards[0], seen.area)
        }
        #expect(fits, "the card at \(seen.cards) of \(seen.area)")
    }

    @Test(arguments: [false, true], [false, true])
    func onAWideDisplayItStandsInTheLeadingThird(failure: Bool, rightToLeft: Bool) async throws {
        try await check(size: CGSize(width: 874, height: 402), rightToLeft: rightToLeft, failure: failure) {
            card, area in
            let fromLeading = rightToLeft ? area.maxX - card.maxX : card.minX - area.minX
            return fromLeading >= ClosedKeysPlacement.neighbourInset - 1
                && fromLeading + card.width <= area.width / 3 + 1
        }
    }

    @Test(arguments: [AndroidTurn.left, .right])
    func whileAndroidIsSidewaysItStandsInTheLeadingThirdOfAndroidsScreen(_ turn: AndroidTurn) async throws {
        try await check(size: CGSize(width: 402, height: 700), turn: turn, failure: false) { card, area in
            // The person's width lies along the display's height.
            card.height <= area.height / 3 && min(card.maxY - area.minY, area.maxY - card.minY) <= area.height / 3 + 1
        }
    }

    /// A display taller than it is wide, and a wide one whose third is too narrow for a card.
    @Test(arguments: [(402.0, 700.0), (560.0, 400.0)])
    func elsewhereItStaysInTheMiddle(width: Double, height: Double) async throws {
        try await check(size: CGSize(width: width, height: height), failure: false) { card, area in
            abs(card.midX - area.midX) < 1
        }
    }
}
