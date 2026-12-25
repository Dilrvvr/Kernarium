// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// How the guest's display presents itself to VoiceOver: a container of one
/// element that covers it, and the texts are the child's. With Android's
/// screen reader on, a touch must reach the guest with VoiceOver silent, which
/// only a child element of the display does when it carries the direct-touch
/// trait and `silentOnTouch`. The Simulator has no VoiceOver, so this reads
/// the structure and not the speech.
@MainActor
struct GuestDisplayAccessibilityTests {
    private let words = GuestDisplayAccessibility(
        label: "Android screen", value: "Android\u{2019}s screen reader on", hint: "Touches go to Android.")

    private func display(width: CGFloat = 400, height: CGFloat = 300) -> GuestMetalView {
        GuestMetalView(frame: CGRect(x: 0, y: 0, width: width, height: height), device: nil)
    }

    private func direct(_ takesFocus: Bool = false) -> GuestDisplayAccessibility {
        var accessibility = words
        accessibility.directTouch = true
        accessibility.takesFocus = takesFocus
        return accessibility
    }

    @Test func withTheScreenReaderOffTheDisplayIsAContainerOfOnePlainElement() throws {
        let view = display()
        view.applyAccessibility(words)
        #expect(!view.isAccessibilityElement)
        #expect(view.accessibilityElements?.count == 1)
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(element.accessibilityLabel == words.label)
        #expect(element.accessibilityValue == words.value)
        #expect(element.accessibilityHint == words.hint)
        #expect(element.accessibilityTraits == .none)
        #expect(element.accessibilityFrameInContainerSpace == view.bounds)
        #expect(view.accessibilityLabel == nil)
    }

    @Test func withoutDescriptionTheDisplayIsNoElement() {
        let view = display()
        view.applyAccessibility(direct())
        view.applyAccessibility(nil)
        #expect(!view.isAccessibilityElement)
        #expect(view.accessibilityElements == nil)
        #expect(view.accessibilityLabel == nil)
    }

    @Test func withTheScreenReaderOnTheDisplayIsAContainerOfOneDirectTouchElement() throws {
        let view = display()
        view.applyAccessibility(direct())
        #expect(!view.isAccessibilityElement)
        let elements = try #require(view.accessibilityElements)
        #expect(elements.count == 1)
        let element = try #require(elements.first as? UIAccessibilityElement)
        #expect(element.accessibilityContainer as? UIView === view)
        #expect(element.accessibilityTraits == .allowsDirectInteraction)
        #expect(element.accessibilityDirectTouchOptions == .silentOnTouch)
        #expect(element.accessibilityDirectTouchOptions.contains(.silentOnTouch))
        #expect(!element.accessibilityDirectTouchOptions.contains(.requiresActivation))
    }

    @Test func theElementOffersTheActionItIsGivenAndRunsItOnce() throws {
        let view = display()
        var runs = 0
        view.accessibilityActionHandler = { runs += 1 }
        var accessibility = words
        accessibility.actionName = "Turn on Android\u{2019}s screen reader"
        view.applyAccessibility(accessibility)
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        let actions = try #require(element.accessibilityCustomActions)
        #expect(actions.map(\.name) == ["Turn on Android\u{2019}s screen reader"])
        // The same name again keeps the action VoiceOver is on.
        view.applyAccessibility(accessibility)
        #expect(element.accessibilityCustomActions?.first === actions.first)
        #expect(actions[0].actionHandler?(actions[0]) == true)
        #expect(runs == 1)
        // Without a name there is none.
        accessibility.actionName = nil
        view.applyAccessibility(accessibility)
        #expect((element.accessibilityCustomActions ?? []).isEmpty)
    }

    @Test func theTextsAreTheElementsAndTheContainerHasNone() throws {
        let view = display()
        view.applyAccessibility(direct())
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(element.accessibilityLabel == words.label)
        #expect(element.accessibilityValue == words.value)
        #expect(element.accessibilityHint == words.hint)
        #expect(view.accessibilityLabel == nil)
        #expect(view.accessibilityValue == nil)
        #expect(view.accessibilityHint == nil)
        #expect(view.accessibilityTraits == .none)
    }

    @Test func theElementCoversTheDisplayAndFollowsItsLayout() throws {
        let view = display(width: 400, height: 300)
        view.applyAccessibility(direct())
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(element.accessibilityFrameInContainerSpace == view.bounds)
        // A rotation, a window resize or a new resolution scale gives the view
        // other bounds; the element follows them with the layout.
        view.frame = CGRect(x: 0, y: 0, width: 300, height: 520)
        view.layoutIfNeeded()
        #expect(element.accessibilityFrameInContainerSpace == CGRect(x: 0, y: 0, width: 300, height: 520))
    }

    @Test func theSameElementServesEveryUpdateWhileTheScreenReaderStaysOn() throws {
        let view = display()
        view.applyAccessibility(direct())
        let first = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        var changed = direct()
        changed.value = "Turning off Android\u{2019}s screen reader\u{2026}"
        view.applyAccessibility(changed)
        let second = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(first === second)
        #expect(second.accessibilityValue == changed.value)
        #expect(view.accessibilityElements?.count == 1)
    }

    @Test func turningTheScreenReaderOffOrOnGivesTheDisplayAnotherElement() throws {
        let view = display()
        view.applyAccessibility(direct())
        let on = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        view.applyAccessibility(words)
        let off = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(off !== on)
        #expect(off.accessibilityLabel == words.label)
        #expect(off.accessibilityTraits == .none)
        // And on again: a new element, not a stale one.
        view.applyAccessibility(direct())
        let again = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(again !== on && again !== off)
        #expect(again.accessibilityTraits == .allowsDirectInteraction)
        #expect(view.accessibilityElements?.count == 1)
    }

    // MARK: Beside the cards

    @Test func onlyTheDirectTouchElementKeepsClearOfTheCards() throws {
        let view = display(width: 400, height: 300)
        var covers = [CGRect(x: 50, y: 20, width: 300, height: 60)]
        view.accessibilityCovers = { covers }
        view.applyAccessibility(direct())
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(element.accessibilityFrameInContainerSpace == CGRect(x: 0, y: 80, width: 400, height: 220))
        // The element asks each time its frame is read: the display is told nothing.
        covers = [CGRect(x: 50, y: 220, width: 300, height: 60)]
        #expect(element.accessibilityFrameInContainerSpace == CGRect(x: 0, y: 0, width: 400, height: 220))
        covers = []
        #expect(element.accessibilityFrameInContainerSpace == view.bounds)
        // Asked what is under a finger, the application answers for the plain element itself.
        covers = [CGRect(x: 50, y: 20, width: 300, height: 60)]
        view.applyAccessibility(words)
        let plain = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(plain.accessibilityFrameInContainerSpace == view.bounds)
    }

    /// What the application says takes its own touches is found under a finger there and never the display, whether
    /// Android's screen reader is on or off: on iOS 26 the window's hit test says "display" under SwiftUI's views too.
    @Test(arguments: [false, true])
    func aFingerOnACardFindsNoDisplay(readerOn: Bool) throws {
        let view = display(width: 400, height: 300)
        view.frame.origin = CGPoint(x: 0, y: 60)
        let window = UIWindow(frame: CGRect(x: 0, y: 0, width: 400, height: 500))
        window.addSubview(view)
        window.isHidden = false
        defer { window.isHidden = true }
        var covered = words
        covered.directTouch = readerOn
        var covers = [CGRect(x: 50, y: 80, width: 300, height: 60)]
        view.accessibilityCovers = { covers }
        view.applyAccessibility(covered)
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        func found(_ x: CGFloat, _ y: CGFloat) -> AnyObject? {
            view.accessibilityHitTest(window.convert(CGPoint(x: x, y: y), to: view), event: nil) as AnyObject?
        }
        #expect(found(200, 81) == nil && found(200, 139) == nil, "the display is found on the card")
        #expect(found(200, 78) === element && found(200, 142) === element, "the display is not found beside the card")
        covers = []
        #expect(found(200, 100) === element, "the display is not found where the card was")
    }

    /// Each thing over the display takes its share: a card at the top, the message bar at the bottom and the side keys
    /// on one edge leave the rest, and a screen or sheet over all of it leaves nothing.
    @Test func everyCoverKeepsTheElementOut() throws {
        let view = display(width: 400, height: 300)
        var covers = [
            CGRect(x: 50, y: 20, width: 300, height: 60), CGRect(x: 0, y: 240, width: 400, height: 60),
            CGRect(x: 364, y: 90, width: 36, height: 124),
        ]
        view.accessibilityCovers = { covers }
        view.applyAccessibility(direct())
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(element.accessibilityFrameInContainerSpace == CGRect(x: 0, y: 80, width: 364, height: 160))
        covers = [CGRect(x: -1000, y: -1000, width: 3000, height: 3000)]
        let nothing = element.accessibilityFrameInContainerSpace
        #expect(nothing.width * nothing.height == 0, "a sheet leaves \(nothing)")
    }

    @Test func thePartBesideTheCardsIsTheLargestOnOneSideOfThem() {
        let area = CGRect(x: 0, y: 0, width: 400, height: 300)
        let sides: [(CGRect, CGRect)] = [
            (CGRect(x: 50, y: -10, width: 300, height: 60), CGRect(x: 0, y: 50, width: 400, height: 250)),
            (CGRect(x: 50, y: 250, width: 300, height: 90), CGRect(x: 0, y: 0, width: 400, height: 250)),
            (CGRect(x: 0, y: 20, width: 80, height: 260), CGRect(x: 80, y: 0, width: 320, height: 300)),
            (CGRect(x: 320, y: 20, width: 80, height: 260), CGRect(x: 0, y: 0, width: 320, height: 300)),
            (CGRect(x: 50, y: 400, width: 300, height: 60), area),
            (.zero, area),
        ]
        for (cards, part) in sides {
            #expect(GuestMetalView.largestPart(of: area, beside: [cards]) == part, "\(cards)")
        }
    }

    /// Below the message bar there is more of this display than above it, and the keyboard is over all of that: the
    /// element keeps what is above the bar.
    @Test func theBarAndTheKeyboardUnderItLeaveWhatIsAboveThem() throws {
        let view = display(width: 400, height: 600)
        view.accessibilityCovers = {
            [CGRect(x: 0, y: 200, width: 400, height: 150), CGRect(x: -1000, y: 350, width: 2400, height: 1000)]
        }
        view.applyAccessibility(direct())
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        #expect(element.accessibilityFrameInContainerSpace == CGRect(x: 0, y: 0, width: 400, height: 200))
    }

    // MARK: The layout

    /// A display in a window reports a layout as its size or scale changes, and none where only its words for
    /// VoiceOver do. Without words, as before a run and in Kernarium, every update reports: a start may wait for it.
    @Test func otherWordsForVoiceOverAreNoNewLayout() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        var reports = 0
        var shown: GuestMetalView?
        func display(
            _ accessibility: GuestDisplayAccessibility?, _ scale: GuestDisplayScale = .points, height: CGFloat = 300,
            focus: Bool = false
        ) -> some View {
            GuestDisplayView(scale: scale, accessibility: accessibility, hardwareFocus: focus) { view, _ in
                (shown, reports) = (view, reports + 1)
            }
            .frame(width: 300, height: height)
        }
        /// How many layouts are reported from `change` on until the display is at rest with `value`.
        func reported(value: String?, _ change: () -> Void) async throws -> Int {
            let before = reports
            change()
            #expect(
                await ScreenTree.eventuallyTrue {
                    (shown?.accessibilityElements?.first as? GuestDisplayElement)?.accessibilityValue == value
                }, "the display does not say \(value ?? "nothing")")
            try await Task.sleep(for: .milliseconds(300))
            return reports - before
        }
        let host = UIHostingController(rootView: display(words))
        #expect(try await reported(value: words.value) { lease.window.rootViewController = host } > 0)
        var other = words
        other.value = "Turning off Android\u{2019}s screen reader\u{2026}"
        #expect(try await reported(value: other.value) { host.rootView = display(other) } == 0)
        var touched = other
        touched.directTouch = true
        #expect(try await reported(value: other.value) { host.rootView = display(touched) } == 0)
        #expect(try await reported(value: other.value) { host.rootView = display(touched, .native) } == 1)
        #expect(try await reported(value: other.value) { host.rootView = display(touched, .native, height: 200) } > 0)
        #expect(try await reported(value: nil) { host.rootView = display(nil, .native, height: 200) } > 0)
        #expect(try await reported(value: nil) { host.rootView = display(nil, .native, height: 200, focus: true) } > 0)
    }

    // MARK: Where VoiceOver's focus goes

    /// A display in a window, so that it may take VoiceOver's focus, with the posts it makes collected.
    private func displayInAWindow(posts: Posts) -> GuestMetalView {
        let view = display()
        view.postsScreenChange = { posts.elements.append($0) }
        view.voiceOverRunning = { true }
        let window = UIWindow(frame: view.frame)
        window.addSubview(view)
        posts.window = window
        return view
    }

    /// What a display has posted, and the window that holds it.
    @MainActor private final class Posts {
        var elements: [Any] = []
        var window: UIWindow?
    }

    @Test func theElementTakesVoiceOversFocusAsItAppearsAndAsTheCoverGoes() throws {
        let posts = Posts()
        let view = displayInAWindow(posts: posts)
        view.applyAccessibility(direct(false))
        #expect(posts.elements.isEmpty, "covered: no focus")
        view.applyAccessibility(direct(true))
        #expect(posts.elements.count == 1)
        view.applyAccessibility(direct(true))
        #expect(posts.elements.count == 1, "once for each time the cover goes")
        view.applyAccessibility(direct(false))
        view.applyAccessibility(direct(true))
        #expect(posts.elements.count == 2)
    }

    @Test func aDisplayWhoseFocusIsKeptElsewhereDoesNotTakeItAsItAppearsOrAsTheCoverGoes() throws {
        let posts = Posts()
        let view = displayInAWindow(posts: posts)
        var kept = direct(true)
        kept.focusKept = true
        view.applyAccessibility(kept)
        #expect(posts.elements.isEmpty, "the element appears while the focus is kept")
        view.applyAccessibility(direct(false))
        view.applyAccessibility(kept)
        #expect(posts.elements.isEmpty, "the cover goes while the focus is kept")
    }

    @Test func theEndOfWhatKeepsTheFocusElsewhereIsNoMomentForTheDisplayToTakeIt() throws {
        let posts = Posts()
        let view = displayInAWindow(posts: posts)
        var kept = direct(true)
        kept.focusKept = true
        view.applyAccessibility(kept)
        view.applyAccessibility(direct(true))
        #expect(posts.elements.isEmpty, "the person's own landing ended it; the focus is theirs")
        // The next time something covers the display and goes, it takes the focus as it always did.
        view.applyAccessibility(direct(false))
        view.applyAccessibility(direct(true))
        #expect(posts.elements.count == 1)
    }

    @Test func theElementThatAppearsAfterTheFocusWasKeptTakesItWhereItWasNotKept() throws {
        let posts = Posts()
        let view = displayInAWindow(posts: posts)
        view.applyAccessibility(words)
        view.applyAccessibility(direct(true))
        #expect(posts.elements.count == 1)
    }

    @Test func activatingTheElementSendsTheGuestNoTouch() throws {
        let view = display()
        view.applyAccessibility(direct())
        let element = try #require(view.accessibilityElements?.first as? UIAccessibilityElement)
        // Handled: the default would tap the guest at the activation point.
        #expect(element.accessibilityActivate())
    }
}
