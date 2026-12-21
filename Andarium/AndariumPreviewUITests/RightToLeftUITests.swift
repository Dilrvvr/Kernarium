// SPDX-License-Identifier: GPL-2.0-or-later
import CoreGraphics
import UIKit
import XCTest

/// Android's side of the screen is the screen's own, not the person's language's. The side keys stand on the
/// right edge, as a phone's own do, and the guest's picture (here the preview's mock Android) is drawn left to
/// right: its clock, its date and its navigation keys keep their places when the language reads right to
/// left. The session opens once in English and once in Arabic, and the two are compared: where the keys are,
/// and the guest's pixels, which a mirrored picture or keys on the other edge would change at once.
///
/// What is Andarium's own mirrors with the language and is compared the same way: a ruler rises from the
/// right, as a slider does, and the rail of the profiles stands where their text starts.
final class RightToLeftUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    private static let english = ["en", "en_US"]
    private static let arabic = ["ar", "ar_AE"]

    /// What the session put on the screen.
    private struct Shown {
        var window: CGRect
        var keys: CGRect
        var keysLabel: String
        var guest: CGRect
        /// The window's picture cut to the guest's frame.
        var picture: CGImage
    }

    /// Opens `screen` in a language and reads the keys named `identifier` and the window's picture once the keys
    /// have landed. The closed keys fade when idle, so the launch holds them whole.
    @MainActor
    private func show(_ screen: String, keys identifier: String, language: [String]) throws -> Shown {
        try XCTSkipUnless(
            SessionKeys.expected == .closed, "this display holds the keys in an open rail, not on an edge")
        let app = XCUIApplication()
        app.launchArguments =
            ["-AppleLanguages", "(\(language[0]))", "-AppleLocale", language[1], "-screen", screen]
            + ["-sideKeysIdleOpacity", "100", "-sideKeysIdleDelay", "600"]
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        let keys = app.descendants(matching: .any)[identifier]
        XCTAssertTrue(keys.waitForExistence(timeout: 60), "\(language[0]): the keys did not show")
        // The keys slide in with the session.
        let landed = expectation(for: NSPredicate(format: "hittable == true"), evaluatedWith: keys)
        wait(for: [landed], timeout: 20)
        Thread.sleep(forTimeInterval: 1.5)
        let window = app.windows.firstMatch
        let guest = app.descendants(matching: .any)["guest-display"]
        XCTAssertTrue(guest.exists, "\(language[0]): the guest's display is not there")
        let whole = try XCTUnwrap(window.screenshot().image.cgImage, "\(language[0]): no picture")
        let scale = CGFloat(whole.width) / window.frame.width
        let cut = CGRect(
            x: (guest.frame.minX - window.frame.minX) * scale, y: (guest.frame.minY - window.frame.minY) * scale,
            width: guest.frame.width * scale, height: guest.frame.height * scale)
        let picture = try XCTUnwrap(whole.cropping(to: cut.integral), "\(language[0]): no picture of the guest")
        let shown = Shown(
            window: window.frame, keys: keys.frame, keysLabel: keys.label, guest: guest.frame, picture: picture)
        app.terminate()
        return shown
    }

    /// A picture's pixels, four bytes (red, green, blue, alpha) each, row by row from the top.
    private func pixels(_ image: CGImage) -> [UInt8] {
        var buffer = [UInt8](repeating: 0, count: image.width * image.height * 4)
        buffer.withUnsafeMutableBytes { raw in
            let context = CGContext(
                data: raw.baseAddress, width: image.width, height: image.height, bitsPerComponent: 8,
                bytesPerRow: image.width * 4, space: CGColorSpaceCreateDeviceRGB(),
                bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            context?.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
        }
        return buffer
    }

    /// The share of pixels of two pictures that differ by more than a few steps in a colour; 1 for pictures of
    /// two sizes.
    private func differingShare(_ first: CGImage, _ second: CGImage) -> Double {
        guard first.width == second.width, first.height == second.height, first.width > 0 else { return 1 }
        let (a, b) = (pixels(first), pixels(second))
        var differing = 0
        for pixel in 0..<(a.count / 4) {
            let offset = pixel * 4
            if (0..<3).contains(where: { abs(Int(a[offset + $0]) - Int(b[offset + $0])) > 8 }) { differing += 1 }
        }
        return Double(differing) / Double(a.count / 4)
    }

    /// The screens: the closed keys on the guest's picture, and the open keys.
    private static let screens = [("session", "side-keys"), ("session-open", "side-keys-power")]

    @MainActor
    func testTheKeysAndTheGuestsPictureStayWhereTheyAreInArabic() throws {
        for (screen, keys) in Self.screens {
            let english = try show(screen, keys: keys, language: Self.english)
            // The baseline is a phone's: the keys at the right edge of the screen.
            XCTAssertGreaterThan(english.keys.midX, english.window.midX, "en \(screen): the keys are not on the right")

            let arabic = try show(screen, keys: keys, language: Self.arabic)
            XCTAssertNotEqual(arabic.keysLabel, english.keysLabel, "ar \(screen): the session was not in Arabic")
            XCTAssertGreaterThan(arabic.keys.midX, arabic.window.midX, "ar \(screen): the keys are on the left")
            XCTAssertEqual(arabic.window, english.window, "\(screen): the window")
            XCTAssertEqual(arabic.guest, english.guest, "\(screen): the guest's frame")
            for (name, a, e) in [
                ("minX", arabic.keys.minX, english.keys.minX), ("minY", arabic.keys.minY, english.keys.minY),
                ("width", arabic.keys.width, english.keys.width), ("height", arabic.keys.height, english.keys.height),
            ] {
                XCTAssertEqual(a, e, accuracy: 1, "\(screen): the keys' \(name) in Arabic and English")
            }
            // The mock's date, status bar, search bar and Back key are Android's, and are the same pixels.
            let share = differingShare(arabic.picture, english.picture)
            XCTAssertLessThan(share, 0.001, "\(screen): \(share) of the guest differs between Arabic and English")
        }
    }

    // MARK: The ruler

    /// What the processor ruler of the System sheet says after a tap near its left end and after one near its
    /// right end, as the number of processors.
    @MainActor
    private func rulerReadings(language: [String]) throws -> (left: Int, right: Int) {
        let app = XCUIApplication()
        app.launchArguments = [
            "-AppleLanguages", "(\(language[0]))", "-AppleLocale", language[1], "-screen", "system-edit",
        ]
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "the System sheet did not open")
        // The first of the sheet's rulers is the processor's.
        let ruler = app.descendants(matching: .any).matching(identifier: "ruler").element(boundBy: 0)
        XCTAssertTrue(ruler.waitForExistence(timeout: 60), "\(language[0]): no ruler")
        func read(at x: CGFloat) throws -> Int {
            ruler.coordinate(withNormalizedOffset: CGVector(dx: x, dy: 0.5)).tap()
            let value = try XCTUnwrap(ruler.value as? String, "\(language[0]): the ruler has no value")
            return try XCTUnwrap(Int(value.filter(\.isNumber)), "\(language[0]): the ruler says \(value)")
        }
        let readings = (left: try read(at: 0.02), right: try read(at: 0.98))
        app.terminate()
        return readings
    }

    /// A ruler mirrors as a slider does: in English the count rises from the left, and in Arabic it rises from
    /// the right, so a tap at either end sets the end it is on.
    @MainActor
    func testTheRulerRisesFromRightToLeftInArabic() throws {
        let english = try rulerReadings(language: Self.english)
        XCTAssertLessThan(english.left, english.right, "en: the ruler does not rise from the left: \(english)")
        let arabic = try rulerReadings(language: Self.arabic)
        XCTAssertGreaterThan(arabic.left, arabic.right, "ar: the ruler does not rise from the right: \(arabic)")
        XCTAssertEqual(arabic.left, english.right, "the ruler's two ends in Arabic and English")
        XCTAssertEqual(arabic.right, english.left, "the ruler's two ends in Arabic and English")
    }

    // MARK: The rails of the profiles

    /// The number of strongly coloured pixels (the rail's dots are the accent colour) of the first root row of
    /// the Profiles sheet, in a strip of the row at each of its edges.
    @MainActor
    private func railDots(_ screen: String, arguments: [String], language: [String]) throws -> (left: Int, right: Int) {
        let app = XCUIApplication()
        app.launchArguments =
            ["-AppleLanguages", "(\(language[0]))", "-AppleLocale", language[1], "-screen", screen] + arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        let root = app.descendants(matching: .any)["profiles-root"].firstMatch
        XCTAssertTrue(root.waitForExistence(timeout: 60), "\(language[0]) \(screen): no profile")
        Thread.sleep(forTimeInterval: 1.5)
        let window = app.windows.firstMatch
        let whole = try XCTUnwrap(window.screenshot().image.cgImage, "\(language[0]): no picture")
        let scale = CGFloat(whole.width) / window.frame.width
        // The sheet is narrower than the window on an iPad: the row's own edges are the strips'.
        let row = root.frame
        let strip: CGFloat = 40 * scale
        let top = Int((row.minY - window.frame.minY) * scale)
        let bottom = Int((row.maxY - window.frame.minY) * scale)
        let data = pixels(whole)
        func count(from first: Int) -> Int {
            var found = 0
            for y in max(0, top)..<min(whole.height, bottom) {
                for x in first..<min(whole.width, first + Int(strip)) {
                    let offset = (y * whole.width + x) * 4
                    let channels = (0..<3).map { Int(data[offset + $0]) }
                    if (channels.max() ?? 0) - (channels.min() ?? 0) > 90 { found += 1 }
                }
            }
            return found
        }
        let left = count(from: Int((row.minX - window.frame.minX) * scale))
        let right = count(from: Int((row.maxX - window.frame.minX) * scale - strip))
        app.terminate()
        return (left, right)
    }

    /// The rail of a tree stands on the side its rows' text starts on: the left in English and the right in
    /// Arabic.
    @MainActor
    func testTheRailOfTheProfilesStandsOnTheSideTheTextStartsOn() throws {
        let several = ["-machines", "Work,Games,Music", "-machineInUse", "Default"]
        for screen in ["profiles", "profiles-many"] {
            let english = try railDots(screen, arguments: several, language: Self.english)
            XCTAssertGreaterThan(
                english.left, english.right * 3, "en \(screen): the rail is not on the left: \(english)")
            let arabic = try railDots(screen, arguments: several, language: Self.arabic)
            XCTAssertGreaterThan(arabic.right, arabic.left * 3, "ar \(screen): the rail is not on the right: \(arabic)")
        }
    }
}
