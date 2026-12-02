// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import CoreGraphics
import Foundation
import ObjectiveC
import Testing
import UIKit
@testable import Andarium

/// Does `HousingTable` still say what the Simulator says. The table is data in native pixels,
/// made from two sources that only a Simulator on a Mac has, read here and nowhere in the
/// application:
///
/// - **The notches** from the framebuffer mask of each iPhone device type (the PDF its
///   `profile.plist` names), which hides the notch's glass. The body is the hidden run at the top
///   centre: its depth is the rows it takes, and its width the run's at a quarter of that depth,
///   below the ears where it meets the top edge. Mask pixels are converted to the display's
///   native pixels (the mask is drawn for the logical screen, the display's width is in the
///   device type's `capabilities.plist`).
/// - **The islands** from UIKit's private `UIScreen._exclusionArea`, which the Simulator answers
///   per model, so the running Simulator checks its own row only; running the test on each of the
///   sixteen island models' Simulators covers the table.
///
/// It is opt-in (`TEST_RUNNER_ANDARIUM_HOUSING_DRIFT=1` on `xcodebuild`), since it reads the Mac's
/// CoreSimulator device types (`TEST_RUNNER_ANDARIUM_DEVICE_TYPES` names another folder than
/// `/Library/Developer/CoreSimulator/Profiles/DeviceTypes`) and a private UIKit method. A phone's
/// glass can differ from the Simulator's model of it, which only a device shows.
@MainActor
@Suite(.serialized)
struct HousingTableDriftTests {
    static let environment = ProcessInfo.processInfo.environment
    static let enabled = environment["ANDARIUM_HOUSING_DRIFT"] == "1"
    static let deviceTypes = URL(
        fileURLWithPath: environment["ANDARIUM_DEVICE_TYPES"] ?? "/Library/Developer/CoreSimulator/Profiles/DeviceTypes",
        isDirectory: true)

    // MARK: The generator

    /// A device type of the Simulator that is an iPhone with a framebuffer mask.
    struct DeviceType {
        var name: String
        var models: [String]
        /// The last iOS the type runs, nil where there is none.
        var maximumRuntime: String?
        var mask: URL
        /// The display's width in native pixels.
        var displayWidth: Int

        /// Whether the type runs iOS 26 or later, which is what the application supports.
        var runsCurrentSystems: Bool {
            guard let maximumRuntime else { return true }
            return (Double(maximumRuntime.split(separator: ".").first.map(String.init) ?? "0") ?? 0) >= 26
        }
    }

    /// Every iPhone device type under `root` that carries a mask.
    static func deviceTypes(under root: URL) throws -> [DeviceType] {
        let names = try FileManager.default.contentsOfDirectory(atPath: root.path)
            .filter { $0.hasPrefix("iPhone") && $0.hasSuffix(".simdevicetype") }.sorted()
        return try names.compactMap { entry in
            let resources = root.appendingPathComponent(entry).appendingPathComponent("Contents/Resources")
            let profile = try plist(resources.appendingPathComponent("profile.plist"))
            guard let mask = profile["framebufferMask"] as? String, let model = profile["modelIdentifier"] as? String else {
                return nil
            }
            let capabilities = try plist(resources.appendingPathComponent("capabilities.plist"))
            guard let width = mainDisplay(in: capabilities)?["width"] as? Int else { return nil }
            let represented = profile["representedModelIdentifiers"] as? [String] ?? []
            return DeviceType(
                name: String(entry.dropLast(".simdevicetype".count)), models: Array(Set([model] + represented)).sorted(),
                maximumRuntime: profile["maxRuntimeVersion"] as? String,
                mask: resources.appendingPathComponent("\(mask).pdf"), displayWidth: width)
        }
    }

    private static func plist(_ url: URL) throws -> [String: Any] {
        let data = try Data(contentsOf: url)
        return try #require(try PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any])
    }

    /// The first display of the capabilities with screen ID 1: the device's own.
    private static func mainDisplay(in value: Any) -> [String: Any]? {
        if let dictionary = value as? [String: Any] {
            if dictionary["screenID"] as? Int == 1, dictionary["width"] != nil { return dictionary }
            for child in dictionary.values { if let found = mainDisplay(in: child) { return found } }
        } else if let array = value as? [Any] {
            for child in array { if let found = mainDisplay(in: child) { return found } }
        }
        return nil
    }

    /// The notch the mask hides, in mask pixels: its depth, and its width a quarter of the way
    /// down. Nil for a mask with no notch (an island's, which is open, or none).
    static func notch(ofMask url: URL) -> (width: Int, depth: Int, maskWidth: Int)? {
        guard let document = CGPDFDocument(url as CFURL), let page = document.page(at: 1) else { return nil }
        let box = page.getBoxRect(.mediaBox)
        let width = Int(box.width), height = Int(box.height)
        guard width > 0, height > 0,
              let context = CGContext(
                data: nil, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue),
              let data = context.data
        else { return nil }
        context.translateBy(x: -box.minX, y: -box.minY)
        context.drawPDFPage(page)
        let pixels = data.bindMemory(to: UInt8.self, capacity: width * height * 4)
        // Row 0 is the top of the image.
        func visible(_ x: Int, _ y: Int) -> Bool { pixels[(y * width + x) * 4 + 3] >= 128 }
        var widths = [Int]()
        for y in 0..<(height / 5) {
            let centre = width / 2
            if visible(centre, y) { continue }
            var left = centre, right = centre
            while left > 0 && !visible(left - 1, y) { left -= 1 }
            while right < width - 1 && !visible(right + 1, y) { right += 1 }
            // A row hidden edge to edge is a corner's.
            if left == 0 || right == width - 1 { continue }
            widths.append(right - left + 1)
        }
        guard !widths.isEmpty else { return nil }
        return (widths[Int(Double(widths.count) * 0.25)], widths.count, width)
    }

    /// The notch rows the Simulator's device types give, by model: the iPhones that run iOS 26 and
    /// later.
    static func generatedNotches(under root: URL) throws -> [String: Housing] {
        var masks = [URL: (width: Int, depth: Int, maskWidth: Int)?]()
        var rows = [String: Housing]()
        for type in try deviceTypes(under: root) {
            guard type.runsCurrentSystems else { continue }
            let measured: (width: Int, depth: Int, maskWidth: Int)?
            if let known = masks[type.mask] {
                measured = known
            } else {
                measured = notch(ofMask: type.mask)
                masks[type.mask] = .some(measured)
            }
            guard let measured else { continue }
            let scale = Double(type.displayWidth) / Double(measured.maskWidth)
            let housing = Housing.notch(
                width: Int((Double(measured.width) * scale).rounded()), depth: Int((Double(measured.depth) * scale).rounded()))
            for model in type.models { rows[model] = housing }
        }
        return rows
    }

    // MARK: The islands, from the running Simulator

    /// UIKit's own reading of the sensor housing, in points, from the one place it keeps it.
    static func exclusionArea(of screen: UIScreen) -> CGRect? {
        let selector = NSSelectorFromString("_exclusionArea")
        guard screen.responds(to: selector), let object = screen.perform(selector)?.takeUnretainedValue() as? NSObject else {
            return nil
        }
        if let value = object.value(forKey: "rect") as? NSValue { return value.cgRectValue }
        return nil
    }

    /// The folding phone's camera is told by its fold reading (`FoldReading.occlusions`), and the table
    /// has no row for it.
    static let foldingModels: Set<String> = ["iPhone19,4"]

    // MARK: The tests

    @Test(.enabled(if: HousingTableDriftTests.enabled))
    func theNotchRowsAreWhatTheDeviceTypesMasksHide() throws {
        let generated = try Self.generatedNotches(under: Self.deviceTypes)
        #expect(!generated.isEmpty, "no iPhone device type of this Mac carries a notch mask")
        for (model, housing) in generated.sorted(by: { $0.key < $1.key }) {
            #expect(HousingTable.notches[model] == housing, "\(model): the table has \(String(describing: HousingTable.notches[model])), the mask hides \(housing)")
        }
        // Every row of the table is a model of the Simulator, still a notch.
        for model in HousingTable.notches.keys.sorted() {
            #expect(generated[model] != nil, "\(model) is in the table, and no device type of this Mac has a notch for it")
        }
    }

    @Test(.enabled(if: HousingTableDriftTests.enabled))
    func noIslandOrNotchModelIsInBothTablesAndEveryModelOfTheDeviceTypesIsKnownOrHasNoHousing() throws {
        let models = Set(HousingTable.notches.keys).union(HousingTable.islands.keys)
        #expect(models.count == HousingTable.notches.count + HousingTable.islands.count)
        let known = try Self.deviceTypes(under: Self.deviceTypes).flatMap(\.models)
        for model in models.sorted() {
            #expect(known.contains(model), "\(model) is in the table and no device type of this Mac has it")
        }
    }

    /// The other way: a model the Simulator has, that runs iOS 26 or later and has a housing, is in the table. A
    /// device type with a mask and no notch in it is an island (or the folding phone's camera, which the
    /// fold reading tells), so one the table lacks fails here, with the next Xcode's new model. The island's own
    /// numbers are the next test's, on the model that runs it.
    @Test(.enabled(if: HousingTableDriftTests.enabled))
    func everyIslandModelOfTheDeviceTypesIsInTheTable() throws {
        let notches = try Self.generatedNotches(under: Self.deviceTypes)
        var checked = 0
        for type in try Self.deviceTypes(under: Self.deviceTypes) where type.runsCurrentSystems {
            for model in type.models where notches[model] == nil && !Self.foldingModels.contains(model) {
                checked += 1
                #expect(HousingTable.islands[model] != nil, "\(model) (\(type.name)) has a mask with no notch and the table has no island row for it")
            }
        }
        #expect(checked > 0, "no device type of this Mac is an island model")
    }

    @Test(.enabled(if: HousingTableDriftTests.enabled))
    func theRunningSimulatorsIslandIsTheTablesRow() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = try #require(lease.window.windowScene?.screen)
        let model = HousingTable.model()
        let area = Self.exclusionArea(of: screen)
        let scale = Double(screen.nativeScale)
        if case .island(let x, let y, let width, let height)? = HousingTable.islands[model] {
            let rect = try #require(area, "\(model) is an island model in the table, and UIKit reports no exclusion area")
            let read = (rect.minX * scale, rect.minY * scale, rect.width * scale, rect.height * scale)
            // A native pixel of rounding, the half pixel an island may sit off centre included.
            #expect(abs(read.0 - Double(x)) <= 1, "\(model): x \(read.0), the table \(x)")
            #expect(abs(read.1 - Double(y)) <= 1, "\(model): y \(read.1), the table \(y)")
            #expect(abs(read.2 - Double(width)) <= 1, "\(model): width \(read.2), the table \(width)")
            #expect(abs(read.3 - Double(height)) <= 1, "\(model): height \(read.3), the table \(height)")
        } else if HousingTable.notches[model] == nil, !Self.foldingModels.contains(model),
                  UIDevice.current.userInterfaceIdiom == .phone, let area, area.minY > 5, area.width < screen.bounds.width * 0.8 {
            Issue.record("\(model) reports an island of \(area) and the table has no row for it")
        }
    }
}
