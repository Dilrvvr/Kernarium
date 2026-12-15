// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import CoreGraphics
import Foundation
import Testing
import UIKit
@testable import Andarium

#if targetEnvironment(simulator)
/// Android's Vulkan in the iOS Simulator, on a real guest: Android lists one
/// Vulkan device, the guest's driver over the Simulator's software Vulkan
/// driver, and frames presented through it reach the screen.
///
/// The application boots the guest as it launches, and the case reads it
/// through the application's own adb client. It completes the guest's
/// first-run setup, so it runs only in a guest of its own, and only when the
/// launch asks:
///
///     TEST_RUNNER_ANDARIUM_VULKAN_TESTS=1 TEST_RUNNER_ANDARIUM_START=normal \
///         TEST_RUNNER_ANDARIUM_GUEST_INSTANCE=simulator-vulkan
///
/// A run that does not ask reports the case as skipped. Inside the case every
/// unmet need is a failure and nothing returns early, so a passed case always
/// presented. `tests/integration/android/run_andarium_simulator_vulkan.py`
/// counts a pass only with the two `SIMULATOR_VULKAN:` lines the case prints
/// on the way: the devices Android listed, and what the tool said.
@Suite(.serialized)
struct SimulatorVulkanTests {
    private static let instance = "simulator-vulkan"
    private static let frames = 300
    private static let log = "/data/local/tmp/simulator-vulkan.log"
    private static let picture = "/data/local/tmp/simulator-vulkan.png"

    nonisolated private static var asked: Bool {
        ProcessInfo.processInfo.environment["ANDARIUM_VULKAN_TESTS"] == "1"
    }

    /// The colours `kernarium_vk_present` clears its frames to, as its source
    /// computes them.
    private static let clearColours: [[Int]] = (0..<60).map { frame in
        [frame, (frame + 20) % 60, (frame + 40) % 60].map { Int((Double($0) / 59 * 255).rounded()) }
    }

    /// The names of the Vulkan devices in the output of `cmd gpu vkjson`.
    private static func deviceNames(vkjson: Data) throws -> [String] {
        let document = try #require(
            try? JSONSerialization.jsonObject(with: vkjson) as? [String: Any],
            "vkjson printed no JSON object: \(String(decoding: vkjson.prefix(400), as: UTF8.self))")
        let devices = try #require(document["devices"] as? [[String: Any]], "vkjson lists no devices")
        return try devices.map { device in
            let properties = try #require(device["properties"] as? [String: Any], "a device has no properties")
            return try #require(properties["deviceName"] as? String, "a device has no name")
        }
    }

    /// The red, green and blue of each pixel in the square of `side` pixels at
    /// the middle of a PNG.
    private static func middle(of png: Data, side: Int) throws -> [[Int]] {
        let image = try #require(UIImage(data: png)?.cgImage, "the screenshot is no picture")
        try #require(image.width >= side && image.height >= side, "the screenshot is \(image.width)x\(image.height)")
        let square = CGRect(x: (image.width - side) / 2, y: (image.height - side) / 2, width: side, height: side)
        let cropped = try #require(image.cropping(to: square))
        var bytes = [UInt8](repeating: 0, count: side * side * 4)
        let drawn = bytes.withUnsafeMutableBytes { buffer in
            // The picture's own colour space, so that drawing converts nothing.
            guard
                let context = CGContext(
                    data: buffer.baseAddress, width: side, height: side, bitsPerComponent: 8, bytesPerRow: side * 4,
                    space: image.colorSpace ?? CGColorSpaceCreateDeviceRGB(),
                    bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)
            else { return false }
            context.draw(cropped, in: CGRect(x: 0, y: 0, width: side, height: side))
            return true
        }
        try #require(drawn, "the screenshot could not be drawn")
        return stride(from: 0, to: bytes.count, by: 4).map { [Int(bytes[$0]), Int(bytes[$0 + 1]), Int(bytes[$0 + 2])] }
    }

    /// The share of `pixels` within 2 a channel of the clear colour that the
    /// most of them are near, and that colour.
    private static func clearShare(of pixels: [[Int]]) -> (share: Double, colour: [Int]) {
        var best = (share: 0.0, colour: [Int]())
        for colour in clearColours {
            let near = pixels.filter { pixel in zip(pixel, colour).allSatisfy { abs($0 - $1) <= 2 } }.count
            let share = Double(near) / Double(pixels.count)
            if share > best.share { best = (share, colour) }
        }
        return best
    }

    @Test(
        .enabled(if: SimulatorVulkanTests.asked, "runs only with ANDARIUM_VULKAN_TESTS=1, in a guest of its own"),
        .timeLimit(.minutes(25)))
    func androidPresentsThroughTheSimulatorsVulkanDriver() async throws {
        let environment = ProcessInfo.processInfo.environment
        try #require(
            environment["ANDARIUM_GUEST_INSTANCE"] == Self.instance,
            "the case completes first-run setup, so it needs ANDARIUM_GUEST_INSTANCE=\(Self.instance)")
        try #require(environment["ANDARIUM_START"] == "normal", "the application must boot the guest (ANDARIUM_START=normal)")
        let operations = try await readyOperations()

        let setup = try await operations.shell(
            "settings put global device_provisioned 1 && settings put secure user_setup_complete 1"
                + " && pm disable-user --user 0 org.lineageos.setupwizard && input keyevent KEYCODE_HOME",
            limit: .seconds(30))
        try #require(
            setup.exitCode == 0,
            "first-run setup: \(setup.text) \(String(decoding: setup.stderr, as: UTF8.self))")

        let listed = try await operations.shell("cmd gpu vkjson", limit: .seconds(30))
        try #require(listed.exitCode == 0, "cmd gpu vkjson: \(String(decoding: listed.stderr, as: UTF8.self))")
        let names = try Self.deviceNames(vkjson: listed.stdout)
        print("SIMULATOR_VULKAN: Android's Vulkan devices: \(names)")
        try #require(
            names.count == 1 && names[0].hasPrefix("Virtio-GPU Venus (lavapipe"),
            "Android's Vulkan devices: \(names)")

        // A session of its own, so that the tool outlives the shell that
        // started it.
        let started = try await operations.shell(
            "rm -f \(Self.log) \(Self.picture);"
                + " setsid kernarium_vk_present \(Self.frames) > \(Self.log) 2>&1 < /dev/null &",
            limit: .seconds(15))
        try #require(started.exitCode == 0, "the tool did not start: \(started.text)")

        // A screenshot counts only while the tool still runs after it, so the
        // colour on it is a frame the tool presented and nothing left behind.
        var shown = (share: 0.0, colour: [Int]())
        var running = true
        let pictured = ContinuousClock.now + .seconds(20)
        while shown.share < 0.9, running, ContinuousClock.now < pictured {
            try await Task.sleep(for: .milliseconds(500))
            let taken = try await operations.shell(
                "screencap -p \(Self.picture) && pidof kernarium_vk_present", limit: .seconds(15))
            guard taken.exitCode == 0 else {
                running = try await operations.shell("pidof kernarium_vk_present", limit: .seconds(10)).exitCode == 0
                continue
            }
            let png = try await operations.shell("cat \(Self.picture)", limit: .seconds(15))
            shown = Self.clearShare(of: try Self.middle(of: png.stdout, side: 64))
        }
        print("SIMULATOR_VULKAN: \(Int(shown.share * 100)) % of the sample is the clear colour \(shown.colour)")
        #expect(
            shown.share >= 0.9,
            "no screenshot showed a presented frame (tool still running: \(running)); best \(shown)")

        var said = ""
        let presented = ContinuousClock.now + .seconds(120)
        while !said.contains("presented "), ContinuousClock.now < presented {
            try await Task.sleep(for: .seconds(2))
            said = try await operations.shell("cat \(Self.log)", limit: .seconds(15)).text
        }
        print("SIMULATOR_VULKAN: kernarium_vk_present said:\n\(said)")
        #expect(said.contains("presented \(Self.frames) of \(Self.frames) frames"), "\(said)")
        _ = try await operations.shell("rm -f \(Self.log) \(Self.picture)", limit: .seconds(15))
    }
}
#endif
