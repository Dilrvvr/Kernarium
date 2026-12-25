// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Testing
import UIKit

@testable import Andarium

/// Where a person sees Android's screen (`FaceIDPresentationTracker`): one value while the view, the window and
/// the scene are the same, and the key window of an active scene as the place a person can act.
@MainActor
@Suite struct FaceIDPresentationTrackerTests {
    private final class Place {
        var reading: FaceIDPresentationTracker.Reading?
        init() {
            reading = FaceIDPresentationTracker.Reading(
                view: NSObject(), window: NSObject(), scene: NSObject(), windowHidden: false, windowIsKey: true,
                sceneState: .foregroundActive)
        }
        lazy var tracker = FaceIDPresentationTracker { [weak self] in self?.reading }
    }

    @Test func theSameViewWindowAndSceneAreOnePresentation() {
        let place = Place()
        let first = place.tracker.read()
        #expect(first != nil)
        #expect(place.tracker.read() === first)
    }

    @Test func aSheetOfiOSsOwnMakesTheSceneInactiveAndKeepsThePlaceButNotTheAction() {
        let place = Place()
        let first = place.tracker.read()
        #expect(place.tracker.window?.acts == true)
        place.reading?.sceneState = .foregroundInactive
        #expect(place.tracker.read() === first)
        #expect(place.tracker.window?.acts != true)
        place.reading?.sceneState = .foregroundActive
        #expect(place.tracker.read() === first)
        #expect(place.tracker.window?.acts == true)
    }

    @Test func aWindowThatIsNotTheKeyOneIsTheSamePlaceAndNoPlaceToAct() {
        let place = Place()
        let first = place.tracker.read()
        place.reading?.windowIsKey = false
        #expect(place.tracker.read() === first)
        #expect(place.tracker.window?.acts != true)
        place.reading?.windowIsKey = true
        #expect(place.tracker.window?.acts == true)
    }

    @Test func aHiddenWindowABackgroundSceneAndNoWindowAreNoPlaceAtAll() {
        let place = Place()
        #expect(place.tracker.read() != nil)
        place.reading?.windowHidden = true
        #expect(place.tracker.read() == nil)
        #expect(place.tracker.window?.acts != true)
        place.reading?.windowHidden = false
        place.reading?.sceneState = .background
        #expect(place.tracker.read() == nil)
        #expect(place.tracker.window?.acts != true)
        place.reading = nil
        #expect(place.tracker.read() == nil)
        #expect(place.tracker.window?.acts != true)
    }

    @Test func anotherWindowSceneOrViewIsAnotherPresentationAndALostOneNeverComesBack() {
        let place = Place()
        let first = place.tracker.read()
        let reading = place.reading
        place.reading?.window = NSObject()
        let other = place.tracker.read()
        #expect(other != nil && other !== first)
        place.reading = reading
        #expect(place.tracker.read() !== first)
        place.reading?.scene = NSObject()
        let scene = place.tracker.read()
        #expect(scene !== other)
        place.reading?.view = NSObject()
        #expect(place.tracker.read() !== scene)
        // Gone and back is another place too, as the view that was is not known again.
        let before = place.tracker.read()
        place.reading = nil
        _ = place.tracker.read()
        place.reading = FaceIDPresentationTracker.Reading(
            view: NSObject(), window: NSObject(), scene: NSObject(), windowHidden: false, windowIsKey: true,
            sceneState: .foregroundActive)
        #expect(place.tracker.read() !== before)
    }

    @Test func onlyTheSceneOfTheGuestIsTheOneItsNoticesAreAbout() {
        let place = Place()
        let scene = place.reading?.scene
        #expect(place.tracker.isTheScene(scene))
        #expect(!place.tracker.isTheScene(NSObject()))
        #expect(!place.tracker.isTheScene(nil))
        place.reading = nil
        #expect(!place.tracker.isTheScene(scene))
    }
}
