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

    @Test func aReleaseThatNamesBluetoothOffersItAndTheTwoNamesAreIndependent() {
        #expect(ReleaseBootOptions.bluetoothName == "bluetooth")
        #expect(ReleaseBootOptions(manifest: manifest(["bluetooth"])) == ReleaseBootOptions(bluetooth: true))
        #expect(ReleaseBootOptions(manifest: manifest(["safe_mode", "bluetooth"])) == ReleaseBootOptions(safeMode: true, bluetooth: true))
        #expect(!ReleaseBootOptions(manifest: manifest(["safe_mode"])).bluetooth)
        for options in [["Bluetooth"], ["bluetooth "], ["blue_tooth"], ["ble"]] {
            #expect(!ReleaseBootOptions(manifest: manifest(options)).bluetooth, "options \(options)")
        }
        #expect(!ReleaseBootOptions(manifest: manifest(nil)).bluetooth)
        #expect(!ReleaseBootOptions(manifest: manifest(["bluetooth", "bluetooth"])).bluetooth)
        #expect(ReleaseBootOptions().bluetooth == false)
    }

    @Test func aReleaseThatNamesTheClipboardOffersItAndTheNamesAreIndependent() {
        #expect(ReleaseBootOptions.clipboardName == "clipboard")
        #expect(ReleaseBootOptions(manifest: manifest(["clipboard"])) == ReleaseBootOptions(clipboard: true))
        #expect(
            ReleaseBootOptions(manifest: manifest(["safe_mode", "bluetooth", "edges", "clipboard"]))
                == ReleaseBootOptions(safeMode: true, bluetooth: true, edges: true, clipboard: true))
        for other in ["safe_mode", "bluetooth", "edges"] {
            #expect(!ReleaseBootOptions(manifest: manifest([other])).clipboard, "option \(other)")
        }
        #expect(!ReleaseBootOptions(manifest: manifest(["clipboard"])).bluetooth)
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

    @Test func aReleaseThatNamesEdgesTakesTheScreensShapeAtBootAndTheNamesAreIndependent() {
        #expect(ReleaseBootOptions.edgesName == "edges")
        #expect(ReleaseBootOptions(manifest: manifest(["edges"])) == ReleaseBootOptions(edges: true))
        #expect(
            ReleaseBootOptions(manifest: manifest(["safe_mode", "bluetooth", "edges"]))
                == ReleaseBootOptions(safeMode: true, bluetooth: true, edges: true))
        #expect(!ReleaseBootOptions(manifest: manifest(["safe_mode", "bluetooth"])).edges)
        #expect(!ReleaseBootOptions(manifest: manifest(["edges"])).safeMode)
        #expect(!ReleaseBootOptions(manifest: manifest(["edges"])).bluetooth)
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
