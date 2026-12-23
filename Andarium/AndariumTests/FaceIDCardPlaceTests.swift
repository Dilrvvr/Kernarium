// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Where the card of Android's sensor stands: in the middle of an upright or upside-down display, and while Android is
/// turned sideways at the side of the person's screen that Android's prompt leaves free, whichever way words run.
@MainActor
struct FaceIDCardPlaceTests {
    @MainActor private final class Seen {
        let covers = TouchCovers()
        var cards: [CGRect] { covers.places }
        var area = CGRect.zero
    }

    private func model(failure: Bool, screen: ScreenReading? = nil) -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                displayEdges: 1, appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        if let screen {
            model.screenNativeScale = 1
            model.screenArea = .whole
            model.screen = screen
            model.releaseTakesEdgesAtBoot = true
            model.refreshPlan()
            model.edgesRunBegan(told: model.edgesNeed?.payload)
        }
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
        model given: AppModel? = nil, _ placed: @escaping (_ card: CGRect, _ area: CGRect) -> Bool
    ) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let seen = Seen()
        let hud = SessionHud(stats: { EmptyView() })
            .collectsTouchCovers(in: seen.covers)
            .frame(width: size.width, height: size.height)
            .onGeometryChange(for: CGRect.self) { $0.frame(in: .global) } action: { seen.area = $0 }
            .environment(\.androidTurn, turn)
            .environment(\.layoutDirection, rightToLeft ? .rightToLeft : .leftToRight)
            .dynamicTypeSize(.large)
        _ = ScreenTree.host(hud, model: given ?? model(failure: failure), in: lease)
        let fits = await ScreenTree.eventuallyTrue {
            seen.cards.count == 1 && seen.area.width > 0 && placed(seen.cards[0], seen.area)
        }
        #expect(fits, "the card at \(seen.cards) of \(seen.area)")
    }

    /// The distance of the card from the person's left and right sides of a turned display, along the glass: the
    /// person's left is the glass's top with the device turned counter-clockwise, its bottom turned clockwise.
    private static func fromPersonsSides(_ card: CGRect, in area: CGRect, turn: AndroidTurn) -> (CGFloat, CGFloat) {
        let top = card.minY - area.minY
        let bottom = area.maxY - card.maxY
        return turn == .left ? (top, bottom) : (bottom, top)
    }

    /// Android's prompt is over the right two thirds of the person's screen with the device turned counter-clockwise
    /// and over the left two thirds turned clockwise: the card is in the third it leaves.
    @Test(arguments: [(AndroidTurn.left, false), (.left, true), (.right, false), (.right, true)], [false, true])
    func whileAndroidIsSidewaysItStandsAtTheSideItsPromptLeavesFree(
        _ turned: (turn: AndroidTurn, rightToLeft: Bool), failure: Bool
    ) async throws {
        let turn = turned.turn
        try await check(
            size: CGSize(width: 402, height: 700), turn: turn, rightToLeft: turned.rightToLeft, failure: failure
        ) { card, area in
            let (fromLeft, fromRight) = Self.fromPersonsSides(card, in: area, turn: turn)
            // The person's width lies along the display's height.
            let free = turn == .left ? fromLeft : fromRight
            return free >= ClosedKeysPlacement.neighbourInset - 1 && free + card.height <= area.height / 3 + 1
        }
    }

    /// With Android on an iPhone's whole screen its picture runs past the safe area at the prompt's free side, and
    /// the card ends at the picture's third, not at the safe area's.
    @Test(arguments: [AndroidTurn.left, .right], [false, true])
    func onTheWholeScreenItStandsInTheThirdOfAndroidsPicture(_ turn: AndroidTurn, failure: Bool) async throws {
        let screen = ScreenFixtures.island()
        let model = model(failure: failure, screen: screen)
        let picture = try #require(model.guestArea)
        #expect(picture.minY < screen.safeArea.minY, "the picture runs past the safe area")
        // The hosted display stands for the safe area, whose top the card's distance is from.
        let end = picture.height / 3 - (screen.safeArea.minY - picture.minY)
        try await check(size: screen.safeArea.size, turn: turn, failure: failure, model: model) { card, area in
            let (fromLeft, fromRight) = Self.fromPersonsSides(card, in: area, turn: turn)
            let free = turn == .left ? fromLeft : fromRight
            return free >= ClosedKeysPlacement.neighbourInset - 1 && free + card.height <= end + 1
        }
    }

    /// Android's prompt is at the foot of a display it shows upright or upside down, a wide one too.
    @Test(arguments: [AndroidTurn.upright, .upsideDown], [false, true])
    func uprightItStaysInTheMiddleOfAWideDisplay(_ turn: AndroidTurn, rightToLeft: Bool) async throws {
        for failure in [false, true] {
            try await check(
                size: CGSize(width: 874, height: 402), turn: turn, rightToLeft: rightToLeft, failure: failure
            ) { card, area in
                abs(card.midX - area.midX) < 1
            }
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
