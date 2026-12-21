// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// What a release says its start can take (`android.boot_options`): read
/// from the manifest, and nothing is offered for a list that is not one.
struct ReleaseBootOptionsTests {
    private func manifest(_ options: Any?, android: Bool = true) -> Data {
        var object: [String: Any] = ["schema": 8, "release_id": "lineage24-test"]
        if android {
            var section: [String: Any] = ["abi_list": ["arm64-v8a"]]
            if let options { section["boot_options"] = options }
            object["android"] = section
        }
        return try! JSONSerialization.data(withJSONObject: object)
    }

    @Test func aReleaseThatNamesSafeModeSupportsIt() {
        #expect(ReleaseBootOptions(manifest: manifest(["safe_mode"])).safeMode)
        #expect(ReleaseBootOptions.safeModeName == "safe_mode")
    }

    /// A release made before Bluetooth LE was dropped still names `bluetooth`: it offers nothing now.
    @Test func aReleaseThatNamesBluetoothOffersNothingAndTheOtherNamesStillCount() {
        #expect(ReleaseBootOptions(manifest: manifest(["bluetooth"])) == ReleaseBootOptions())
        #expect(ReleaseBootOptions(manifest: manifest(["safe_mode", "bluetooth"])) == ReleaseBootOptions(safeMode: true))
        #expect(
            ReleaseBootOptions(manifest: manifest(["safe_mode", "bluetooth", "edges", "clipboard"]))
                == ReleaseBootOptions(safeMode: true, edges: true, clipboard: true))
    }

    @Test func aReleaseThatNamesTheClipboardOffersItAndTheNamesAreIndependent() {
        #expect(ReleaseBootOptions.clipboardName == "clipboard")
        #expect(ReleaseBootOptions(manifest: manifest(["clipboard"])) == ReleaseBootOptions(clipboard: true))
        #expect(
            ReleaseBootOptions(manifest: manifest(["safe_mode", "edges", "clipboard"]))
                == ReleaseBootOptions(safeMode: true, edges: true, clipboard: true))
        for other in ["safe_mode", "bluetooth", "edges"] {
            #expect(!ReleaseBootOptions(manifest: manifest([other])).clipboard, "option \(other)")
        }
        #expect(!ReleaseBootOptions(manifest: manifest(["clipboard"])).edges)
        for options in [["Clipboard"], ["clipboard "], ["clip_board"], ["copy_paste"]] {
            #expect(!ReleaseBootOptions(manifest: manifest(options)).clipboard, "options \(options)")
        }
        // No list, no android section, no JSON, a list of repeated names or of another kind: no clipboard.
        #expect(!ReleaseBootOptions(manifest: manifest(nil)).clipboard)
        #expect(!ReleaseBootOptions(manifest: manifest(nil, android: false)).clipboard)
        #expect(!ReleaseBootOptions(manifest: Data("not json".utf8)).clipboard)
        #expect(!ReleaseBootOptions(manifest: manifest(["clipboard", "clipboard"])).clipboard)
        #expect(!ReleaseBootOptions(manifest: manifest(["clipboard", 7])).clipboard)
        #expect(ReleaseBootOptions(manifest: manifest(["something_new", "clipboard"])).clipboard)
        #expect(ReleaseBootOptions().clipboard == false)
    }

    @Test func aReleaseThatNamesTheSensorOffersFaceIDAndTheNamesAreIndependent() {
        #expect(ReleaseBootOptions.biometricName == "biometric")
        #expect(ReleaseBootOptions(manifest: manifest(["biometric"])) == ReleaseBootOptions(biometric: true))
        #expect(
            ReleaseBootOptions(manifest: manifest(["safe_mode", "clipboard", "biometric", "edges"]))
                == ReleaseBootOptions(safeMode: true, edges: true, clipboard: true, biometric: true))
        for other in ["safe_mode", "bluetooth", "edges", "clipboard"] {
            #expect(!ReleaseBootOptions(manifest: manifest([other])).biometric, "option \(other)")
        }
        #expect(!ReleaseBootOptions(manifest: manifest(["biometric"])).clipboard)
        for options in [["Biometric"], ["biometric "], ["fingerprint"], ["face_id"]] {
            #expect(!ReleaseBootOptions(manifest: manifest(options)).biometric, "options \(options)")
        }
        // An image made before the sensor, no list, no android section, no JSON, repeated names or another
        // kind of list: no sensor, which is what a release that is accepted today carries.
        #expect(!ReleaseBootOptions(manifest: manifest(["safe_mode", "clipboard", "edges"])).biometric)
        #expect(!ReleaseBootOptions(manifest: manifest(nil)).biometric)
        #expect(!ReleaseBootOptions(manifest: manifest(nil, android: false)).biometric)
        #expect(!ReleaseBootOptions(manifest: Data("not json".utf8)).biometric)
        #expect(!ReleaseBootOptions(manifest: manifest(["biometric", "biometric"])).biometric)
        #expect(!ReleaseBootOptions(manifest: manifest(["biometric", 7])).biometric)
        #expect(ReleaseBootOptions(manifest: manifest(["something_new", "biometric"])).biometric)
        #expect(ReleaseBootOptions().biometric == false)
    }

    @Test func aReleaseThatNamesWideColourOffersItAndTheNamesAreIndependent() {
        #expect(ReleaseBootOptions.wideColourName == "wide_colour")
        #expect(ReleaseBootOptions(manifest: manifest(["wide_colour"])) == ReleaseBootOptions(wideColour: true))
        #expect(
            ReleaseBootOptions(manifest: manifest(["safe_mode", "clipboard", "biometric", "edges", "wide_colour"]))
                == ReleaseBootOptions(
                    safeMode: true, edges: true, clipboard: true, biometric: true, wideColour: true))
        for other in ["safe_mode", "bluetooth", "edges", "clipboard", "biometric"] {
            #expect(!ReleaseBootOptions(manifest: manifest([other])).wideColour, "option \(other)")
        }
        #expect(!ReleaseBootOptions(manifest: manifest(["wide_colour"])).edges)
        for options in [["Wide_Colour"], ["wide_colour "], ["wide-colour"], ["wide_color"], ["widecolour"], ["hdr"]] {
            #expect(!ReleaseBootOptions(manifest: manifest(options)).wideColour, "options \(options)")
        }
        // An image made before it, no list, no android section, no JSON, repeated names or another kind of list:
        // no wide colour, which is what every release accepted before this one carries.
        #expect(!ReleaseBootOptions(manifest: manifest(["safe_mode", "clipboard", "biometric", "edges"])).wideColour)
        #expect(!ReleaseBootOptions(manifest: manifest(nil)).wideColour)
        #expect(!ReleaseBootOptions(manifest: manifest(nil, android: false)).wideColour)
        #expect(!ReleaseBootOptions(manifest: Data("not json".utf8)).wideColour)
        #expect(!ReleaseBootOptions(manifest: manifest(["wide_colour", "wide_colour"])).wideColour)
        #expect(!ReleaseBootOptions(manifest: manifest(["wide_colour", 7])).wideColour)
        #expect(ReleaseBootOptions(manifest: manifest(["something_new", "wide_colour"])).wideColour)
        #expect(ReleaseBootOptions().wideColour == false)
        // The five names the publisher can derive fit in the list (the most is eight).
        let all = [
            "safe_mode", "clipboard", "biometric", "edges", "wide_colour", "later_one", "later_two", "later_three",
        ]
        #expect(ReleaseBootOptions(manifest: manifest(all)).wideColour)
    }

    @Test func aReleaseThatNamesEdgesTakesTheScreensShapeAtBootAndTheNamesAreIndependent() {
        #expect(ReleaseBootOptions.edgesName == "edges")
        #expect(ReleaseBootOptions(manifest: manifest(["edges"])) == ReleaseBootOptions(edges: true))
        #expect(
            ReleaseBootOptions(manifest: manifest(["safe_mode", "edges"]))
                == ReleaseBootOptions(safeMode: true, edges: true))
        #expect(!ReleaseBootOptions(manifest: manifest(["safe_mode"])).edges)
        #expect(!ReleaseBootOptions(manifest: manifest(["edges"])).safeMode)
        // A release that does not name it is told the shape after boot, as before.
        #expect(!ReleaseBootOptions(manifest: manifest(nil)).edges)
        #expect(!ReleaseBootOptions(manifest: manifest(nil, android: false)).edges)
        #expect(!ReleaseBootOptions(manifest: Data("not json".utf8)).edges)
        #expect(ReleaseBootOptions().edges == false)
        for options in [["Edges"], ["edges "], ["display_edges"], ["edge"], ["boot_edges"]] {
            #expect(!ReleaseBootOptions(manifest: manifest(options)).edges, "options \(options)")
        }
        // A list that is no list of distinct names states nothing, the name included.
        #expect(!ReleaseBootOptions(manifest: manifest(["edges", "edges"])).edges)
        #expect(!ReleaseBootOptions(manifest: manifest(["edges", 7])).edges)
        #expect(ReleaseBootOptions(manifest: manifest(["something_new", "edges"])).edges)
    }

    @Test func aReleaseWithoutTheListOrTheSectionOrAManifestOfNoUseSupportsNothing() {
        #expect(!ReleaseBootOptions(manifest: manifest(nil)).safeMode)
        #expect(!ReleaseBootOptions(manifest: manifest(nil, android: false)).safeMode)
        #expect(!ReleaseBootOptions(manifest: Data("not json".utf8)).safeMode)
        #expect(!ReleaseBootOptions(manifest: Data("[]".utf8)).safeMode)
        #expect(ReleaseBootOptions(manifest: manifest(nil)) == ReleaseBootOptions())
    }

    @Test func aNameThisReaderDoesNotKnowIsLeftAloneAndTheOthersStillCount() {
        #expect(ReleaseBootOptions(manifest: manifest(["something_new", "safe_mode"])).safeMode)
        #expect(!ReleaseBootOptions(manifest: manifest(["something_new"])).safeMode)
    }

    @Test func aListThatIsNoListOfDistinctNamesSupportsNothing() {
        for options: Any in [
            "safe_mode", ["safe_mode", "safe_mode"], [], [1], [true], ["safe_mode", 7], [["safe_mode"]],
            ["safe_mode": true], NSNull(),
            (0..<9).map { $0 == 0 ? "safe_mode" : "name\($0)" },
        ] {
            #expect(!ReleaseBootOptions(manifest: manifest(options)).safeMode, "options \(options)")
        }
        let eight = (0..<8).map { $0 == 0 ? "safe_mode" : "name\($0)" }
        #expect(ReleaseBootOptions(manifest: manifest(eight)).safeMode, "eight names are the most")
    }

    @Test func theNameIsExactlyTheOneTheImageIsAskedFor() {
        for options in [["Safe_Mode"], ["safe-mode"], ["safe_mode "], ["safemode"]] {
            #expect(!ReleaseBootOptions(manifest: manifest(options)).safeMode, "options \(options)")
        }
    }

    @Test func clipboardRequiresAValidManifestOption() throws {
        #expect(ReleaseBootOptions(manifest: manifest(["clipboard"])).clipboard)
        #expect(ReleaseBootOptions(manifest: manifest(["clipboard", "edges"])).clipboard)
        #expect(!ReleaseBootOptions(manifest: manifest([])).clipboard)
        #expect(!ReleaseBootOptions(manifest: manifest(["bluetooth"])).clipboard)
        #expect(!ReleaseBootOptions(manifest: manifest(["clipboard", "clipboard"])).clipboard)
        #expect(!ReleaseBootOptions(manifest: manifest(["clipboard"], android: false)).clipboard)
    }
}
