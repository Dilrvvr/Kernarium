// SPDX-License-Identifier: GPL-2.0-or-later

import UIKit.UIGestureRecognizerSubclass

/// What the system keyboard is told of the text before its caret. The guest's
/// text is not the application's to read, so the keyboard is given a line that
/// stays as it is, a line break, and what was typed since. It repeats a held
/// Delete only while it sees text to delete, and it puts a space before a word
/// typed by sliding where it sees a word before the caret.
struct GuestKeyboardText {
    static let standIn = String(repeating: "x", count: 31) + "\n"
    /// What was typed since the guest's caret may last have moved, as the
    /// guest received it: ASCII.
    private(set) var typed = ""
    /// What an input method is composing and has not committed.
    var marked = ""
    /// What the keyboard has selected, if it has selected something.
    var selection: Range<Int>?

    var before: String { Self.standIn + typed }
    var text: String { before + marked }
    var length: Int { text.utf16.count }

    /// Return and Tab move the caret to where nothing was typed.
    mutating func type(_ character: Character) {
        typed = character == "\n" || character == "\t" ? "" : String((typed + String(character)).suffix(64))
    }

    mutating func deleteLast() {
        if !typed.isEmpty { typed.removeLast() }
    }

    mutating func forget() {
        typed = ""
        selection = nil
    }

    /// How many typed characters `range` names, when it reaches the caret.
    func typedCount(in range: Range<Int>) -> Int {
        let end = Self.standIn.utf16.count + typed.utf16.count
        guard range.upperBound >= end else { return 0 }
        return max(0, end - max(range.lowerBound, Self.standIn.utf16.count))
    }
}

/// Notes each touch that begins in the window and takes none: what is touched
/// may move the guest's caret. The on-screen keyboard has a window of its own.
final class GuestTouchNotice: UIGestureRecognizer {
    var began: (@MainActor () -> Void)?

    init() {
        super.init(target: nil, action: nil)
        cancelsTouchesInView = false
        delaysTouchesEnded = false
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent) {
        began?()
        state = .failed
    }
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
        keyboardText.marked.isEmpty ? nil : GuestTextRange(keyboardText.before.utf16.count..<keyboardText.length)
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

    /// A replacement takes back what was typed of the text it names, and types
    /// its own. One that names only the stand-in text types its own, or with
    /// none of its own is one deletion.
    func replace(_ range: UITextRange, withText text: String) {
        guard let named = (range as? GuestTextRange)?.range else { return }
        // Two spaces stay two spaces: the keyboard's full stop over the first
        // is for prose, and the guest may be at a shell or a password.
        if text == ".", self.text(in: range) == " " { return }
        let taken = keyboardText.typedCount(in: named)
        if taken > 0 {
            keyboardText.selection = nil
            for _ in 0..<taken { deleteBackward() }
        }
        if !text.isEmpty {
            insertText(text)
        } else if taken == 0, !named.isEmpty {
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
