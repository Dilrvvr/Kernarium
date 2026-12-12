// SPDX-License-Identifier: GPL-2.0-or-later

import Testing
import UIKit

/// The searches of a hosted screen's tree, on views made here. An image view that is no accessibility element answers
/// with words nothing reads out, as UIKit's leftover words make it do (`ScreenTree`), and no search may take them.
@Suite
@MainActor
struct ScreenTreeTests {
    private static let words = "No Google apps"

    /// A button's trait and `words` on an image view, an accessibility element or not, on a screen of its own.
    private func screen(element: Bool) -> (root: UIView, image: UIImageView) {
        let root = UIView()
        let image = UIImageView()
        image.accessibilityLabel = Self.words
        image.accessibilityTraits = .button
        image.isAccessibilityElement = element
        root.addSubview(image)
        return (root, image)
    }

    /// Image views of images from contexts made after `words` were drawn into other contexts, which are gone. UIKit
    /// labels one that is at a gone context's address with those words.
    private func screenOfLaterImages(after words: String) -> UIView {
        let size = CGSize(width: 14, height: 14)
        for _ in 0..<64 {
            UIGraphicsBeginImageContextWithOptions(size, false, 3)
            (words as NSString).draw(at: .zero, withAttributes: [:])
        }
        for _ in 0..<64 { UIGraphicsEndImageContext() }
        let root = UIView()
        for _ in 0..<64 {
            UIGraphicsBeginImageContextWithOptions(size, false, 3)
            root.addSubview(UIImageView(image: UIGraphicsGetImageFromCurrentImageContext()))
            UIGraphicsEndImageContext()
        }
        return root
    }

    /// When no round labels an image view there is nothing to search, and the test is cancelled, not failed.
    @Test func noSearchTakesWordsLeftFromAnEarlierDrawing() throws {
        // Its own words, since what is left behind may label any later image of the run.
        let words = "Words ScreenTreeTests drew and dropped"
        // Which addresses come back is the allocator's choice, so a round may label none.
        var screen: UIView?
        for _ in 0..<8 where screen == nil {
            let made = screenOfLaterImages(after: words)
            if made.subviews.contains(where: { $0.accessibilityLabel?.contains(words) == true }) { screen = made }
        }
        guard let root = screen else { try Test.cancel("no image view took the words") }
        let taken = ScreenTree.first(in: root) { $0.accessibilityLabel?.contains(words) == true }
        #expect(taken == nil)
        #expect(!ScreenTree.labels(in: root).contains { $0.contains(words) })
        #expect(!ScreenTree.distinctNodes(in: root).contains { $0.accessibilityLabel?.contains(words) == true })
    }

    @Test func anImageViewNothingReadsOutIsPassedOverByEverySearch() {
        let (root, image) = screen(element: false)
        #expect(image.accessibilityLabel == Self.words, "the view does not answer the words, and this proves nothing")
        #expect(!ScreenTree.nodes(in: root).contains(image))
        #expect(!ScreenTree.distinctNodes(in: root).contains(image))
        let found = ScreenTree.first(in: root) { $0.accessibilityLabel == Self.words }
        #expect(found == nil)
        #expect(ScreenTree.element(labelled: Self.words, in: root) == nil)
        #expect(ScreenTree.button(labelled: Self.words, in: root) == nil)
        #expect(ScreenTree.control(labelled: Self.words, in: root) == nil)
        #expect(!ScreenTree.labels(in: root).contains(Self.words))
    }

    @Test func anImageViewThatIsAnElementIsFound() {
        let (root, image) = screen(element: true)
        #expect(ScreenTree.nodes(in: root).contains(image))
        #expect(ScreenTree.distinctNodes(in: root).contains(image))
        #expect(ScreenTree.first(in: root) { $0.accessibilityLabel == Self.words } === image)
        #expect(ScreenTree.element(labelled: Self.words, in: root) === image)
        #expect(ScreenTree.button(labelled: Self.words, in: root) === image)
        #expect(ScreenTree.control(labelled: Self.words, in: root) === image)
        #expect(ScreenTree.labels(in: root).contains(Self.words))
    }

    @Test func whatAnUnreadImageViewHoldsIsStillSearched() {
        let (root, image) = screen(element: false)
        let held = UILabel()
        held.text = "Held"
        image.addSubview(held)
        #expect(ScreenTree.nodes(in: root).contains(held))
        #expect(ScreenTree.distinctNodes(in: root).contains(held))
        #expect(ScreenTree.element(labelled: "Held", in: root) === held)
    }

    @Test func aViewNamedTwiceIsListedOnceByTheDistinctWalk() {
        let root = UIView()
        let child = UIView()
        root.addSubview(child)
        root.accessibilityElements = [child]
        #expect(ScreenTree.nodes(in: root).filter { $0 === child }.count == 2)
        #expect(ScreenTree.distinctNodes(in: root).filter { $0 === child }.count == 1)
    }
}
