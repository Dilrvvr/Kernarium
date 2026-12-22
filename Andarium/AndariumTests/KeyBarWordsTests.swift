// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// What VoiceOver is told where the key bar stands in for the side keys: the run's sentence, the way
/// back to VoiceOver, and the hints of Android's screen. A display that folds keeps its side keys
/// and their words.
@MainActor
struct KeyBarWordsTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)
    private let system = SystemInfo(
        version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
    private let talkBack = ScreenReader.services[0]

    private func started(voiceOver: Bool, fold: Bool = false, state: ScreenReaderState? = nil) -> (AppModel, StubDriver)
    {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        if let state { driver.screenReaderState = state }
        model.driver = driver
        model.voiceOverRunning = { voiceOver }
        model.screenReaderWatchInterval = .seconds(3)
        if fold { model.fold = FoldSessionHostingTests.Pose.uprightFlat.reading }
        model.refreshPlan()
        model.start(.normal)
        model.finishBoot(model.bootKind(.normal))
        model.followVoiceOver()
        model.followRunForKeyBar()
        return (model, driver)
    }

    @Test func theRunSaysWhereTheBarsKeysAreAndWhatTheyAre() {
        #expect(
            RootView.spoken(.running(.normal), keyBar: true)
                == "Android is running. The keys at the bottom of the screen are Back, Home, Overview, Volume, Settings, and Power."
        )
        #expect(
            RootView.spoken(.running(.recovery), keyBar: true)
                == "Recovery is running. The keys at the bottom of the screen are Up and Down to move, Power to choose, and Settings."
        )
        // Without the bar the words are the side keys'.
        #expect(
            RootView.spoken(.running(.normal))
                == "Android is running. The side keys on the screen edge have Back, Home and Settings.")
        #expect(RootView.spoken(.home, keyBar: true) == nil && RootView.spoken(.booting(.normal), keyBar: true) == nil)
    }

    @Test func theRunStartIsAnnouncedWithTheBarsWordsWhereTheBarIs() {
        for (fold, expected) in [
            (false, RootView.spoken(.running(.normal), keyBar: true)),
            (true, RootView.spoken(.running(.normal), keyBar: false)),
        ] {
            let (model, _) = started(voiceOver: true, fold: fold)
            var lines: [String] = []
            model.runStartAnnouncer = { text, _ in lines.append(text) }
            model.announceRunStart(.running(.normal))
            #expect(lines == [expected].compactMap { $0 }, "fold \(fold)")
        }
    }

    @Test func theWayBackNamesTheBarWhileItShowsAndTheSideKeysWhenItDoesNot() {
        let (withBar, _) = started(voiceOver: true)
        #expect(withBar.keyBarShown && withBar.session.keysEdge == .bottom)
        #expect(
            ScreenReaderWords.wayBack(withBar.session.keysEdge)
                == "To come back to VoiceOver, touch the keys at the bottom of the screen.")
        let (without, _) = started(voiceOver: false)
        #expect(!without.keyBarShown && without.session.keysEdge != .bottom)
        // A folding display keeps its keys and its words.
        let (folded, _) = started(voiceOver: true, fold: true)
        #expect(!folded.keyBarShown && folded.session.keysEdge != .bottom)
        // The bar goes with the run.
        withBar.powerOff()
        withBar.followRunForKeyBar()
        #expect(!withBar.keyBarShown && withBar.session.keysEdge != .bottom)
    }

    @Test func theWayBackStaysWithTheBarOnceVoiceOverHasStoppedInTheRun() {
        let voiceOver = KeyBarNavigationModelTests.VoiceOverSwitch(true)
        let (model, _) = started(voiceOver: true)
        model.voiceOverRunning = { voiceOver.on }
        voiceOver.on = false
        model.followVoiceOver()
        #expect(model.keyBarShown && model.session.keysEdge == .bottom)
    }

    @Test func theDisplaysHintsNameTheKeysAtTheBottom() async {
        let bar = ScreenReaderWords.displayHintOffKeyBar
        #expect(
            bar == "Open Settings from the keys at the bottom of the screen to turn on Android\u{2019}s screen reader.")
        let setup = ScreenReaderWords.displayHintSetupKeyBar
        #expect(
            setup
                == "Setup needs the built-in screen reader, so open Settings from the keys at the bottom of the screen to turn it on. You can switch to your own later."
        )
        // Off, in setup, and on, for the bar and for the side keys.
        for (state, withBar, side) in [
            (
                ScreenReaderState(
                    installedService: talkBack, enabledServices: [], bootCompleted: true, setupComplete: true), bar,
                ScreenReaderWords.displayHintOff
            ),
            (
                ScreenReaderState(
                    installedService: talkBack, enabledServices: [], bootCompleted: true, setupComplete: false), setup,
                ScreenReaderWords.displayHintSetup
            ),
        ] {
            let (model, _) = started(voiceOver: true, state: state)
            await model.refreshScreenReader()
            let reader = model.session.reader
            #expect(ScreenReaderWords.displayHint(reader, edge: .bottom) == withBar)
            #expect(ScreenReaderWords.displayHint(reader, edge: .right) == side)
            #expect(ScreenReaderWords.displayHint(reader, edge: model.session.keysEdge) == withBar)
        }
        let (model, _) = started(
            voiceOver: true, state: ScreenReaderState(installedService: talkBack, enabledServices: [talkBack]))
        await model.refreshScreenReader()
        #expect(
            ScreenReaderWords.displayHint(model.session.reader, edge: model.session.keysEdge)
                == "Touches go to Android. To come back to VoiceOver, touch the keys at the bottom of the screen.")
    }

    @Test func theFeedbackStepNamesTheBarsSettingsKeyWhereTheBarIsAndTheSideKeysWhereItIsNot() {
        #expect(
            String(localized: SendFeedbackSteps.lastStep(keyBar: true))
                == "Open Settings from the keys at the bottom of the screen, then Send feedback, and attach a bug report."
        )
        #expect(
            String(localized: SendFeedbackSteps.lastStep(keyBar: false))
                == "Tap the side keys, then Settings \u{203A} Send feedback, and attach a bug report.")
        // Home states the step of the run it will start: with VoiceOver on, the bar's.
        let (model, _) = started(voiceOver: true)
        model.phase = .home
        model.followRunForKeyBar()
        #expect(model.keyBarGivesRoom)
        let (side, _) = started(voiceOver: false)
        side.phase = .home
        side.followRunForKeyBar()
        #expect(!side.keyBarGivesRoom)
    }

    /// The names of the keys in each language fit the narrowest iPhone's key, at the largest size the
    /// names grow to and the least they shrink to.
    @Test(arguments: ShippedLanguages.all)
    func theLongestNameFitsTheNarrowestKeyAtTheNamesLargestSize(language: String) throws {
        #expect(BarFace.nameSizeLimit == .xLarge)
        let narrowest =
            KeyBar.keyFrames(in: CGRect(x: 0, y: 0, width: 375, height: 56), recovery: false)
            .map(\.frame.width).min() ?? 0
        let size = UIFont.preferredFont(
            forTextStyle: .caption2, compatibleWith: UITraitCollection(preferredContentSizeCategory: .extraLarge)
        ).pointSize
        let font = UIFont.systemFont(ofSize: size, weight: .semibold)
        let path = try #require(Bundle.main.path(forResource: language, ofType: "lproj"), "\(language)")
        let strings = try #require(Bundle(path: path), "\(language)")
        for key in ["Back", "Home", "Overview", "Volume", "Settings", "Power", "Up", "Down"] {
            let name = strings.localizedString(forKey: key, value: key, table: nil)
            let width = (name as NSString).size(withAttributes: [.font: font]).width
            #expect(width * BarFace.nameMinimumScale <= narrowest, "\(language): \(name): \(width) in \(narrowest)")
        }
    }

    @Test func theNewWordsKeepTalkBackAndTheGuestOutOfTheExplanations() {
        let texts = [
            ScreenReaderWords.wayBack(.bottom), ScreenReaderWords.announcement(on: true, edge: .bottom),
            ScreenReaderWords.displayHintOffKeyBar, ScreenReaderWords.displayHintSetupKeyBar,
            RootView.spoken(.running(.normal), keyBar: true) ?? "",
            RootView.spoken(.running(.recovery), keyBar: true) ?? "",
            String(localized: SendFeedbackSteps.lastStep(keyBar: true)),
        ]
        for text in texts {
            #expect(!text.contains("TalkBack"), "\(text)")
            #expect(!text.localizedCaseInsensitiveContains("guest"), "\(text)")
        }
    }
}
