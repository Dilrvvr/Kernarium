// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
import UIKit
@testable import Andarium

/// What `UndockedKeyboardView` makes of the keyboard's notifications and of the keyboard layout guide, replayed
/// as the system posts and moves them: where it reports the keyboard, and when it asks the focused field to reload
/// its keyboard so that the system posts the frame again. The field and the reader are the test's, in the host
/// window; the field says it has the focus without taking it, so that the system's keyboard stays out of the way
/// and posts none of the frames the test does not.
@MainActor
@Suite(.serialized)
struct UndockedKeyboardReaderTests {
    /// A field that has the focus, and whose input method is composing while the test says so.
    private final class FocusedField: UITextField {
        var composing = false
        override var isFirstResponder: Bool { true }
        override var markedTextRange: UITextRange? {
            composing ? textRange(from: beginningOfDocument, to: beginningOfDocument) : nil
        }
    }

    private final class Reports {
        var last = UndockedKeyboard()
    }

    private final class Nudges {
        var fields: [UIView] = []
    }

    /// A keyboard notification for `frame` (the screen's space), as the system posts it.
    private func postKeyboard(_ frame: CGRect, on screen: UIScreen) {
        NotificationCenter.default.post(
            name: UIResponder.keyboardWillChangeFrameNotification, object: screen,
            userInfo: [
                UIResponder.keyboardFrameBeginUserInfoKey: NSValue(cgRect: .zero),
                UIResponder.keyboardFrameEndUserInfoKey: NSValue(cgRect: frame),
                UIResponder.keyboardIsLocalUserInfoKey: true,
            ])
    }

    private func eventually(_ seconds: Double = 10, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    /// A reader and a field in the host window, which the test has to itself while `body` runs.
    private func withReader(
        _ body: (UndockedKeyboardView, FocusedField, UIScreen, Reports, Nudges) async throws -> Void
    ) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let root = UIViewController()
        lease.window.rootViewController = root
        let reports = Reports()
        let nudges = Nudges()
        let reader = UndockedKeyboardView(nudge: { nudges.fields.append($0) })
        reader.report = { reports.last = $0 }
        reader.frame = root.view.bounds
        root.view.addSubview(reader)
        let field = FocusedField()
        root.view.addSubview(field)
        root.view.layoutIfNeeded()
        try await body(reader, field, lease.window.screen, reports, nudges)
    }

    @Test func aKeyboardDraggedBackDownToTheBottomIsNotTakenForTheFrameItWasParkedAt() async throws {
        try await withReader { reader, _, screen, reports, _ in
            let height: CGFloat = 334
            // Parked at the top, as the system last said. A keyboard that has not been dragged has the guide
            // at the band the system leaves at the bottom, whatever the notification says.
            let parked = CGRect(x: 20, y: 79, width: 334, height: height)
            let band = screen.bounds.maxY - height
            let middle = band - 300
            postKeyboard(parked, on: screen)
            reader.guideMoved(to: band)
            #expect(await eventually { reports.last.frame == parked }, "\(String(describing: reports.last.frame))")
            // The person drags it down: the guide is where the keyboard is, and no notification says so.
            reader.guideMoved(to: middle)
            #expect(await eventually { reports.last.frame?.minY == middle }, "\(String(describing: reports.last.frame))")
            // On down, until its bottom meets the window's: the guide is within the band again.
            reader.guideMoved(to: band + 4)
            #expect(await eventually { reports.last.frame?.minY == band + 4 }, "\(String(describing: reports.last.frame))")
            // The system posts the frame it last had again: it is as stale as before.
            postKeyboard(parked, on: screen)
            try await Task.sleep(for: .milliseconds(800))
            #expect(reports.last.frame?.minY == band + 4, "\(String(describing: reports.last.frame))")
            // A keyboard shown anew, at a frame the system has not posted before, is where it says.
            let shown = CGRect(x: 100, y: 300, width: 334, height: height)
            postKeyboard(shown, on: screen)
            reader.guideMoved(to: band)
            #expect(await eventually { reports.last.frame == shown }, "\(String(describing: reports.last.frame))")
        }
    }

    @Test func aGuideInTheBandSaysNothingOfAKeyboardThatWasNotDragged() async throws {
        try await withReader { reader, _, screen, reports, _ in
            let floated = CGRect(x: 250, y: 713, width: 334, height: 333.5)
            postKeyboard(floated, on: screen)
            reader.guideMoved(to: screen.bounds.maxY - floated.height + 3)
            #expect(await eventually { reports.last.frame == floated }, "\(String(describing: reports.last.frame))")
            // A guide that left room for no keyboard says nothing either.
            reader.guideMoved(to: screen.bounds.maxY)
            try await Task.sleep(for: .milliseconds(800))
            #expect(reports.last.frame == floated, "\(String(describing: reports.last.frame))")
        }
    }

    @Test func anInputMethodComposingIsNotAskedToReloadItsKeyboardAndIsOnceTheCompositionEnds() async throws {
        try await withReader { reader, field, screen, reports, nudges in
            reader.barFieldFocused = true
            field.composing = true
            // The keyboard is reported gone while the field has the focus: its frame is in doubt.
            postKeyboard(CGRect(x: 0, y: screen.bounds.maxY, width: screen.bounds.width, height: 0), on: screen)
            try await Task.sleep(for: .milliseconds(1500))
            #expect(nudges.fields.isEmpty, "the keyboard was reloaded under marked text")
            // The composition ends, and the text changes.
            field.composing = false
            NotificationCenter.default.post(name: UITextField.textDidChangeNotification, object: field)
            #expect(await eventually { nudges.fields.count == 1 }, "no reload once the composition ended")
            #expect(nudges.fields.first === field)
            // Asked once, and the placement is the one the system's silence leaves.
            try await Task.sleep(for: .milliseconds(1200))
            #expect(nudges.fields.count == 1)
            #expect(reports.last.frame == nil)
        }
    }

    @Test func aFieldThatIsNotTheBarsIsNeverAskedToReloadItsKeyboard() async throws {
        try await withReader { reader, _, screen, _, nudges in
            // The bar is closed, or the focus is a sheet's: the reader is told no field of the bar has it.
            reader.barFieldFocused = false
            let gone = CGRect(x: 0, y: screen.bounds.maxY, width: screen.bounds.width, height: 0)
            postKeyboard(gone, on: screen)
            try await Task.sleep(for: .milliseconds(1500))
            #expect(nudges.fields.isEmpty, "a field that is not the bar's was reloaded")
            // The same, with a field of the bar, is asked.
            reader.barFieldFocused = true
            postKeyboard(gone, on: screen)
            #expect(await eventually { nudges.fields.count == 1 }, "a field of the bar was not reloaded")
        }
    }
}
