// SPDX-License-Identifier: GPL-2.0-or-later

import UIKit

/// What the system keyboard is told of the text around its caret. It repeats a
/// held Delete only while it sees text to delete, and the guest's text is not
/// the application's to read, so the keyboard is given a text that stays as it
/// is: Delete is then the guest's Backspace for as long as it is held.
struct GuestKeyboardText {
    static let before = String(repeating: "x", count: 32)
    /// What an input method is composing and has not committed.
    var marked = ""
    /// What the keyboard has selected, if it has selected something.
    var selection: Range<Int>?

    var text: String { Self.before + marked }
    var length: Int { text.utf16.count }
}

private final class GuestTextPosition: UITextPosition {
    let offset: Int

    init(_ offset: Int) {
        self.offset = offset
        super.init()
    }
}

private final class GuestTextRange: UITextRange {
    let range: Range<Int>

    init(_ range: Range<Int>) {
        self.range = range
        super.init()
    }

    override var start: UITextPosition { GuestTextPosition(range.lowerBound) }
    override var end: UITextPosition { GuestTextPosition(range.upperBound) }
    override var isEmpty: Bool { range.isEmpty }
}

private func textOffset(of position: UITextPosition) -> Int { (position as? GuestTextPosition)?.offset ?? 0 }

private func isBackward(_ direction: UITextLayoutDirection) -> Bool { direction == .left || direction == .up }

/// Characters and deletions are the guest's keys (`insertText`,
/// `deleteBackward`); the rest is what the keyboard needs to take the view for
/// a text with a caret at its end.
extension TextGuestMetalView: UITextInput {
    var selectedTextRange: UITextRange? {
        get {
            let end = keyboardText.length
            return GuestTextRange(keyboardText.selection?.clamped(to: 0..<end) ?? end..<end)
        }
        set {
            let range = (newValue as? GuestTextRange)?.range
            keyboardText.selection = range.flatMap { $0.isEmpty ? nil : $0 }
        }
    }

    var markedTextRange: UITextRange? {
        keyboardText.marked.isEmpty ? nil : GuestTextRange(GuestKeyboardText.before.utf16.count..<keyboardText.length)
    }

    func setMarkedText(_ markedText: String?, selectedRange: NSRange) {
        keyboardText.marked = markedText ?? ""
        keyboardText.selection = nil
    }

    /// The composition is committed: its characters are typed now.
    func unmarkText() {
        let composed = keyboardText.marked
        if !composed.isEmpty { insertText(composed) }
    }

    func text(in range: UITextRange) -> String? {
        guard let range = (range as? GuestTextRange)?.range else { return nil }
        let units = Array(keyboardText.text.utf16)
        return String(decoding: units[range.clamped(to: 0..<units.count)], as: UTF16.self)
    }

    /// A replacement types its text; one with no text is one deletion, however
    /// much of the stand-in text it names.
    func replace(_ range: UITextRange, withText text: String) {
        if !text.isEmpty {
            insertText(text)
        } else if !range.isEmpty {
            deleteBackward()
        }
    }

    var beginningOfDocument: UITextPosition { GuestTextPosition(0) }
    var endOfDocument: UITextPosition { GuestTextPosition(keyboardText.length) }

    func textRange(from fromPosition: UITextPosition, to toPosition: UITextPosition) -> UITextRange? {
        let ends = [textOffset(of: fromPosition), textOffset(of: toPosition)]
        return GuestTextRange(ends.min()!..<ends.max()!)
    }

    func position(from position: UITextPosition, offset moved: Int) -> UITextPosition? {
        let target = textOffset(of: position) + moved
        return (0...keyboardText.length).contains(target) ? GuestTextPosition(target) : nil
    }

    func position(from position: UITextPosition, in direction: UITextLayoutDirection, offset: Int) -> UITextPosition? {
        self.position(from: position, offset: isBackward(direction) ? -offset : offset)
    }

    func compare(_ position: UITextPosition, to other: UITextPosition) -> ComparisonResult {
        let (first, second) = (textOffset(of: position), textOffset(of: other))
        return first == second ? .orderedSame : first < second ? .orderedAscending : .orderedDescending
    }

    func offset(from: UITextPosition, to toPosition: UITextPosition) -> Int {
        textOffset(of: toPosition) - textOffset(of: from)
    }

    func position(within range: UITextRange, farthestIn direction: UITextLayoutDirection) -> UITextPosition? {
        isBackward(direction) ? range.start : range.end
    }

    func characterRange(byExtending position: UITextPosition, in direction: UITextLayoutDirection) -> UITextRange? {
        let at = textOffset(of: position)
        return GuestTextRange(isBackward(direction) ? 0..<at : at..<max(at, keyboardText.length))
    }

    func baseWritingDirection(
        for position: UITextPosition, in direction: UITextStorageDirection
    ) -> NSWritingDirection { .leftToRight }

    func setBaseWritingDirection(_ writingDirection: NSWritingDirection, for range: UITextRange) {}

    // The text is nowhere on the screen: the guest draws its own.
    private var caret: CGRect { CGRect(x: bounds.midX, y: bounds.midY, width: 1, height: 1) }
    func firstRect(for range: UITextRange) -> CGRect { caret }
    func caretRect(for position: UITextPosition) -> CGRect { caret }
    func selectionRects(for range: UITextRange) -> [UITextSelectionRect] { [] }
    func closestPosition(to point: CGPoint) -> UITextPosition? { endOfDocument }
    func closestPosition(to point: CGPoint, within range: UITextRange) -> UITextPosition? { range.end }
    func characterRange(at point: CGPoint) -> UITextRange? { nil }
}

/// A Pencil's strokes over the display are the guest's, not handwriting to be
/// turned into typed text.
extension TextGuestMetalView: UIScribbleInteractionDelegate {
    func scribbleInteraction(_ interaction: UIScribbleInteraction, shouldBeginAt location: CGPoint) -> Bool { false }
}
