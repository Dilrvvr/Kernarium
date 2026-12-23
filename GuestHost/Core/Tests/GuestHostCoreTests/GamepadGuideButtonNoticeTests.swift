// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import GuestHostCore

/// iOS's setting for the Home button, as a test says it is.
@MainActor
private final class StandInSettings: GamepadGuideButtonSettings {
    var answer = GamepadGuideButtonOwner.system
    private(set) var reads = 0
    private(set) var opened = 0
    var changed: (@MainActor () -> Void)?

    var owner: GamepadGuideButtonOwner {
        reads += 1
        return answer
    }

    func openSettings() { opened += 1 }

    /// The person changed the setting.
    func change(to value: GamepadGuideButtonOwner) {
        answer = value
        changed?()
    }
}

@MainActor
struct GamepadGuideButtonNoticeTests {
    private let pad = GamepadControllerKind(name: "DualSense Wireless Controller", category: "DualSense")
    private let other = GamepadControllerKind(name: "Xbox Wireless Controller", category: "Xbox One")
    private let settings = StandInSettings()
    private let suite = "GamepadGuideButtonNoticeTests.\(UUID().uuidString)"
    private var defaults: UserDefaults { UserDefaults(suiteName: suite)! }

    private func notice(scope: String? = nil) -> GamepadGuideButtonNotice {
        GamepadGuideButtonNotice(settings: settings, defaults: defaults, scope: scope)
    }

    /// A notice that was up and seen, then dismissed with its controller gone.
    private func tell(_ kinds: [GamepadControllerKind], scope: String? = nil) {
        let notice = notice(scope: scope)
        notice.controllersChanged(kinds)
        notice.shown()
        notice.controllersChanged([])
    }

    @Test func aControllerWhoseButtonIosKeepsIsToldOnce() {
        defer { defaults.removePersistentDomain(forName: suite) }
        let first = notice()
        first.controllersChanged([pad])
        #expect(first.isShowing)
        first.shown()
        first.dismiss()
        #expect(!first.isShowing)
        first.refresh()
        #expect(!first.isShowing, "it was seen")

        let later = notice()
        later.controllersChanged([pad])
        #expect(!later.isShowing, "not at a later start either")
        later.controllersChanged([pad, other])
        #expect(later.isShowing, "another controller is told its own once")
    }

    @Test func theNoticeStaysUntilDismissedThoughItWasSeen() {
        defer { defaults.removePersistentDomain(forName: suite) }
        let notice = notice()
        notice.controllersChanged([pad])
        notice.shown()
        notice.refresh()
        #expect(notice.isShowing, "coming back to the front does not take it away")
        notice.controllersChanged([pad, other])
        notice.dismiss()
        let later = self.notice()
        later.controllersChanged([other])
        #expect(!later.isShowing, "it covered the controller that joined meanwhile")
    }

    @Test func nothingIsSaidWhereTheApplicationHasTheButtonOrNobodyKnows() {
        defer { defaults.removePersistentDomain(forName: suite) }
        for answer in [GamepadGuideButtonOwner.application, .unknown] {
            settings.answer = answer
            let notice = notice()
            notice.controllersChanged([pad])
            #expect(!notice.isShowing)
        }
        // Nobody was told anything, so the default setting is still news.
        settings.answer = .system
        let notice = notice()
        notice.controllersChanged([pad])
        #expect(notice.isShowing)
    }

    @Test func theSettingIsReadOnlyWhileAControllerIsConnected() {
        defer { defaults.removePersistentDomain(forName: suite) }
        let notice = notice()
        notice.refresh()
        notice.controllersChanged([])
        #expect(settings.reads == 0)
    }

    @Test func aNoticeNotYetSeenComesBackWithItsController() {
        defer { defaults.removePersistentDomain(forName: suite) }
        let notice = notice()
        notice.controllersChanged([pad])
        notice.controllersChanged([])
        #expect(!notice.isShowing)
        notice.controllersChanged([pad])
        #expect(notice.isShowing)
    }

    @Test func aNoticeNotYetSeenGoesWithTheOneControllerStillToBeTold() {
        defer { defaults.removePersistentDomain(forName: suite) }
        tell([pad])
        let notice = notice()
        notice.controllersChanged([pad, other])
        #expect(notice.isShowing)
        notice.controllersChanged([pad])
        #expect(!notice.isShowing, "what is left was told already")
        notice.controllersChanged([pad, other])
        #expect(notice.isShowing)
        notice.shown()
        notice.controllersChanged([pad])
        #expect(notice.isShowing, "one that was on the screen stays")
    }

    @Test func aChangedSettingEndsItForGood() {
        defer { defaults.removePersistentDomain(forName: suite) }
        let notice = notice()
        notice.controllersChanged([pad])
        settings.change(to: .application)
        #expect(!notice.isShowing)
        settings.change(to: .system)
        #expect(!notice.isShowing, "the person has been to the setting")
    }

    @Test func openSettingsOpensThePageAndEndsIt() {
        defer { defaults.removePersistentDomain(forName: suite) }
        let notice = notice()
        notice.controllersChanged([pad])
        notice.openSettings()
        #expect(settings.opened == 1)
        #expect(!notice.isShowing)
        notice.refresh()
        #expect(!notice.isShowing)
    }

    @Test func eachScopeIsToldOnItsOwnAndAForgottenOneAgain() {
        defer { defaults.removePersistentDomain(forName: suite) }
        tell([pad])
        let second = notice(scope: "work")
        second.controllersChanged([pad])
        #expect(second.isShowing)
        second.shown()
        second.dismiss()
        let again = notice(scope: "work")
        again.controllersChanged([pad])
        #expect(!again.isShowing)
        GamepadGuideButtonNotice.forget(scope: "work", defaults: defaults)
        let afterwards = notice(scope: "work")
        afterwards.controllersChanged([pad])
        #expect(afterwards.isShowing)
        let first = notice()
        first.controllersChanged([pad])
        #expect(!first.isShowing, "the other scope is as it was")
    }
}
