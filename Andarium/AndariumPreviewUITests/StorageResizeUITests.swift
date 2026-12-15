// SPDX-License-Identifier: GPL-2.0-or-later
import UIKit
import XCTest

/// Home's Storage row in the Simulator preview: at the largest size the row
/// has no note, Resize is drawn dimmed as a disabled button is and answers a
/// tap with an alert that names the size (`-screen home-max`), and below it
/// Resize opens its sheet and is not dimmed (`-screen home`).
final class StorageResizeUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    /// Home, once it is up, with Resize on the screen.
    @MainActor
    private func launch(_ screen: String) -> (XCUIApplication, XCUIElement) {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen]
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        let resize = app.buttons["home-storage-resize"]
        XCTAssertTrue(resize.waitForExistence(timeout: 20), "\(screen) has no Resize")
        for _ in 0..<5 where !resize.isHittable { app.swipeUp() }
        // A touch in the first moments after the launch is lost: the preview is still putting its state in place.
        Thread.sleep(forTimeInterval: 2)
        return (app, resize)
    }

    /// The mean of the red, green and blue values of what the element draws: the accent-tinted capsule is darker
    /// than the dimmed one.
    @MainActor
    private func meanBrightness(of element: XCUIElement) -> Double {
        guard let image = element.screenshot().image.cgImage else { return 0 }
        let width = image.width, height = image.height
        var pixels = [UInt8](repeating: 0, count: width * height * 4)
        let drawn = pixels.withUnsafeMutableBytes { buffer -> Bool in
            guard let context = CGContext(
                data: buffer.baseAddress, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            else { return false }
            context.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
            return true
        }
        guard drawn else { return 0 }
        var total = 0.0
        for index in stride(from: 0, to: pixels.count, by: 4) {
            total += Double(pixels[index]) + Double(pixels[index + 1]) + Double(pixels[index + 2])
        }
        return total / Double(width * height * 3)
    }

    @MainActor
    func testAtTheLargestSizeTheRowHasNoNoteAndResizeLooksDimmedAndShowsAnAlert() {
        let (app, resize) = launch("home-max")
        XCTAssertFalse(app.staticTexts["128 GiB is the largest size"].exists, "the note is still under the bar")
        // Drawn as a disabled button, and still an ordinary one to VoiceOver and to a touch.
        XCTAssertTrue(resize.isEnabled, "Resize is disabled for VoiceOver at the largest size")
        XCTAssertTrue(resize.isHittable, "Resize takes no touch at the largest size")
        resize.tap()
        let alert = app.alerts["128 GiB is the largest size"]
        XCTAssertTrue(alert.waitForExistence(timeout: 10), "Resize at the largest size shows no alert")
        XCTAssertFalse(app.navigationBars["Resize storage"].exists, "the Resize sheet opened under the alert")
        alert.buttons["OK"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 10), "the alert stays after OK")
        XCTAssertFalse(app.navigationBars["Resize storage"].exists, "OK opened the Resize sheet")
    }

    @MainActor
    func testBelowTheLargestSizeResizeOpensItsSheetAndShowsNoAlert() {
        let (app, resize) = launch("home")
        resize.tap()
        XCTAssertTrue(app.navigationBars["Resize storage"].waitForExistence(timeout: 10), "Resize did not open the sheet")
        XCTAssertFalse(app.alerts.firstMatch.exists, "an alert shows over the Resize sheet")
    }

    @MainActor
    func testResizeIsDimmedAtTheLargestSizeAndNotBelowIt() {
        let (below, enabled) = launch("home")
        let enabledBrightness = meanBrightness(of: enabled)
        below.terminate()
        let (largest, dimmed) = launch("home-max")
        let dimmedBrightness = meanBrightness(of: dimmed)
        largest.terminate()
        XCTAssertGreaterThan(
            dimmedBrightness, enabledBrightness + 3,
            "Resize at the largest size (\(dimmedBrightness)) is not drawn paler than Resize below it (\(enabledBrightness))")
    }
}
