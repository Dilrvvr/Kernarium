// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// What `UndockedKeyboardReader` reports, in the window's coordinates: the
/// iPad's undocked keyboard, while it is on screen, and the top and the bottom
/// of the window between its safe areas, which a bar can be between.
struct UndockedKeyboard: Equatable {
    var frame: CGRect?
    var top: CGFloat = 0
    var bottom: CGFloat = 0
}

/// A view that reports where the iPad's undocked keyboard (floating, split
/// or detached from the bottom) is in its window (`TextBarKeyboard`). A docked
/// keyboard, and any keyboard on an iPhone, reports none: the system's safe
/// area already keeps content off it.
/// The keyboard's frame is the one its notifications carry, which the system
/// does not update when the person drags the keyboard, and the keyboard layout
/// guide's top, which follows that drag but is a band of the keyboard's height
/// at the bottom of the window until the keyboard is next dragged (after it
/// floats, after the screen turns and after a launch). A guide that is where
/// that band would be says nothing, and the notification is used, unless the
/// guide has been away from the band since the notification was last new; any
/// other is where the keyboard has been dragged to, which its notification
/// does not say, and then the keyboard is taken as wide as the window.
struct UndockedKeyboardReader: UIViewRepresentable {
    /// Whether the text bar is open and one of its fields has the focus: the only field the reader
    /// ever asks anything of.
    let barFieldFocused: Bool
    let report: (UndockedKeyboard) -> Void

    func makeUIView(context: Context) -> UndockedKeyboardView {
        let view = UndockedKeyboardView()
        view.barFieldFocused = barFieldFocused
        view.report = report
        return view
    }

    func updateUIView(_ view: UndockedKeyboardView, context: Context) {
        view.barFieldFocused = barFieldFocused
        view.report = report
    }
}

final class UndockedKeyboardView: UIView {
    /// Why the last frame may not be where the keyboard is.
    private enum Doubt {
        /// The width changed: the screen turned or the window was resized. The system moves a floating
        /// keyboard then and does not post the frame it ends at, only the ones on the way.
        case resized
        /// A text input has the focus and the keyboard reported none: a keyboard that floats reports
        /// a hide first and does not always follow it with its frame; or the keyboard went while the
        /// input kept the focus.
        case hidden
    }

    /// How long the screen must keep still before a frame in doubt is asked for again.
    private static let quiet: Duration = .milliseconds(400)
    /// How long the system has to answer that.
    private static let answer: Duration = .milliseconds(700)

    var report: ((UndockedKeyboard) -> Void)?
    /// Whether a field of the text bar, open, has the focus. A field of anything else (the Settings sheet,
    /// the snapshots sheet) is never asked to reload its keyboard.
    var barFieldFocused = false
    /// What a frame in doubt is asked with; reloading the focused field's input views makes the system
    /// post the keyboard's frame.
    private let nudge: (UIView) -> Void
    /// The undocked keyboard in the screen's space, as its last notification said.
    private var screenFrame: CGRect?
    private var reported = UndockedKeyboard()
    private var observers: [NSObjectProtocol] = []
    private var width: CGFloat = 0
    /// The top of the keyboard layout guide, in the window's coordinates.
    private var guideTop: CGFloat?
    /// Whether the guide has been seen away from the band since the notification frame was last new: the
    /// keyboard was dragged, which no notification says, and the guide is believed wherever it is.
    private var dragged = false
    private let probe = UIView()
    private var doubt: Doubt?
    /// What the frame was in doubt about when the system was asked for it again.
    private var asked: Doubt?
    private var pending: Task<Void, Never>?

    init(nudge: @escaping (UIView) -> Void = { $0.reloadInputViews() }) {
        self.nudge = nudge
        super.init(frame: .zero)
        isUserInteractionEnabled = false
        isAccessibilityElement = false
        accessibilityElementsHidden = true
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        for observer in observers { NotificationCenter.default.removeObserver(observer) }
        observers = []
        pending?.cancel()
        screenFrame = nil
        doubt = nil
        asked = nil
        dragged = false
        guard window != nil else { return }
        installProbe()
        // Only the frame says what a notification means, not its name: a keyboard that floats reports
        // will-hide with its own frame.
        let names: [Notification.Name] = [
            UIResponder.keyboardWillShowNotification, UIResponder.keyboardWillChangeFrameNotification,
            UIResponder.keyboardDidChangeFrameNotification, UIResponder.keyboardWillHideNotification,
        ]
        observers = names.map { name in
            NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
                let end = note.userInfo?[UIResponder.keyboardFrameEndUserInfoKey] as? CGRect
                MainActor.assumeIsolated { self?.keyboardMoved(to: end) }
            }
        }
        // A frame that waited for a composition to end is asked for when the text next changes, which is
        // when marked text is committed or taken back.
        let edits: [Notification.Name] = [UITextField.textDidChangeNotification, UITextView.textDidChangeNotification]
        observers += edits.map { name in
            NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                MainActor.assumeIsolated { if self?.doubt != nil { self?.publishWhenSettled() } }
            }
        }
        publishSoon()
    }

    private func keyboardMoved(to end: CGRect?) {
        guard let window, let end else { return }
        let answering = asked != nil
        if answering {
            asked = nil
            pending?.cancel()
        }
        if end.width > 0, end.height > 0 {
            // A keyboard on screen: docked, which the safe area keeps content off, or not.
            let frame = TextBarKeyboard.undockedFrame(end, screen: window.screen.coordinateSpace.bounds)
            // The system repeats a frame it has not updated, as it does for a keyboard that was dragged.
            if answering || frame != screenFrame { dragged = false }
            screenFrame = frame
            if doubt == .hidden { doubt = nil }
        } else if answering || focusedBarField == nil {
            // The keyboard going: nobody is typing in the bar, or it was asked for its frame and has none.
            screenFrame = nil
            dragged = false
            doubt = nil
        } else {
            doubt = .hidden
            publishWhenSettled()
            return
        }
        // While the screen turns, the frames are the system's on the way, and the placement waits.
        if doubt == nil { publish() } else { publishWhenSettled() }
    }

    /// A view the keyboard layout guide's top pulls to itself, so that its frame says where the guide is.
    private func installProbe() {
        guard probe.superview == nil else { return }
        probe.isHidden = true
        probe.translatesAutoresizingMaskIntoConstraints = false
        addSubview(probe)
        keyboardLayoutGuide.followsUndockedKeyboard = true
        NSLayoutConstraint.activate([
            probe.topAnchor.constraint(equalTo: keyboardLayoutGuide.topAnchor),
            probe.leadingAnchor.constraint(equalTo: leadingAnchor),
            probe.widthAnchor.constraint(equalToConstant: 1),
            probe.heightAnchor.constraint(equalToConstant: 1),
        ])
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        guard let window else { return }
        // A turn, and a keyboard that is dragged, lay the view out on every frame, and each is a frame on the way.
        if bounds.width != width {
            width = bounds.width
            if screenFrame != nil, doubt == nil { doubt = .resized }
            if screenFrame != nil || doubt != nil { publishWhenSettled() }
        }
        guideMoved(to: convert(probe.frame, to: window).minY)
    }

    /// The keyboard layout guide's top is at `top` in the window's coordinates.
    func guideMoved(to top: CGFloat) {
        guard let window, top != guideTop else { return }
        guideTop = top
        if let notified = screenFrame.map({ window.convert($0, from: window.screen.coordinateSpace) }),
           top < noBand(in: window), abs(top - band(under: notified, in: window)) > Self.bandMargin {
            dragged = true
        }
        if screenFrame != nil || doubt != nil { publishWhenSettled() }
    }

    /// The text field of the bar that has the keyboard, if one does.
    private var focusedBarField: UIView? { barFieldFocused ? window?.focusedTextInput : nil }

    /// A layout runs inside SwiftUI's own, which must not be asked for another from within.
    private func publishSoon() {
        Task { @MainActor [weak self] in self?.publish() }
    }

    /// Publishes once nothing has moved for a while, and asks the system for the keyboard's frame
    /// again first if it is in doubt: reloading the focused input's views makes it post its frame.
    private func publishWhenSettled() {
        pending?.cancel()
        pending = Task { @MainActor [weak self] in
            try? await Task.sleep(for: Self.quiet)
            guard !Task.isCancelled, let self else { return }
            self.settled()
        }
    }

    private func settled() {
        unanswered()
        guard let reason = doubt else { return publish() }
        doubt = nil
        guard let input = focusedBarField else {
            // Nobody is typing in the bar, so nothing has a keyboard to be under.
            if reason == .hidden { screenFrame = nil }
            return publish()
        }
        if (input as? UITextInput)?.markedTextRange != nil {
            // An input method is composing, and reloading the keyboard may commit or drop what it holds. The
            // frame stays in doubt, and the text changing, which ends the composition, asks again.
            doubt = reason
            return publish()
        }
        asked = reason
        nudge(input)
        pending = Task { @MainActor [weak self] in
            try? await Task.sleep(for: Self.answer)
            guard !Task.isCancelled, let self else { return }
            self.unanswered()
            self.publish()
        }
    }

    /// The system was asked for the frame and has not posted one. A keyboard that is there posts its
    /// frame when asked, so one that had reported none and still says nothing is gone. After a turn
    /// the frame stays as it was.
    private func unanswered() {
        if asked == .hidden { screenFrame = nil }
        asked = nil
    }

    /// How far a guide may be from the band and still be taken for it.
    private static let bandMargin: CGFloat = 24

    /// The guide's top when it leaves no room for a keyboard: the bottom safe area's edge.
    private func noBand(in window: UIWindow) -> CGFloat { window.bounds.maxY - window.safeAreaInsets.bottom - 2 }

    /// Where the guide's top is for a keyboard of the height of `notified`, the band the system leaves
    /// at the bottom whether or not the keyboard is there.
    private func band(under notified: CGRect, in window: UIWindow) -> CGFloat { window.bounds.maxY - notified.height }

    /// Where the keyboard is in the window: the notification's frame, or the guide's top once it has been dragged.
    private func placedFrame(in window: UIWindow, space: UICoordinateSpace) -> CGRect? {
        guard let notified = screenFrame.map({ window.convert($0, from: space) }) else { return nil }
        guard let top = guideTop, top < noBand(in: window) else { return notified }
        // In the band, the guide says nothing, unless it has been away from it since the notification: then
        // it is where the keyboard was dragged back to.
        if abs(top - band(under: notified, in: window)) <= Self.bandMargin, !dragged { return notified }
        return CGRect(x: window.bounds.minX, y: top, width: window.bounds.width, height: notified.height)
    }

    private func publish() {
        guard let window else { return }
        let space = window.screen.coordinateSpace
        let now = UndockedKeyboard(
            frame: placedFrame(in: window, space: space), top: window.safeAreaInsets.top,
            bottom: window.bounds.height - window.safeAreaInsets.bottom)
        guard now != reported else { return }
        reported = now
        report?(now)
    }
}

private extension UIView {
    /// The text input of this view or below it that has the keyboard.
    var focusedTextInput: UIView? {
        if isFirstResponder, self is UITextInput { return self }
        for view in subviews {
            if let found = view.focusedTextInput { return found }
        }
        return nil
    }
}
