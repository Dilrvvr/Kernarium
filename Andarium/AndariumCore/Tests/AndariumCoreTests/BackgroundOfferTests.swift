// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// What Home offers as a background mode and what is in force: the media
/// passthrough is on only where the image has the reader tool and the
/// application has its client.
struct BackgroundOfferTests {
    private let manifest = """
        {
          "android": { "major": 17, "build_id": "CP2A.260605.016", "security_patch": "2026-10-01" },
          "kernel": { "page_size": 4096, "release": "6.18.54-g4bcc3653b86a" },
          "product_family": "lineage-24-mainline-6.18-4k",
          "release_id": "20261031-los24-r4"
        }
        """

    private func info(bridge: String?) throws -> SystemInfo {
        let text = bridge.map {
            manifest.replacingOccurrences(of: "\"major\": 17,", with: "\"major\": 17, \"media_bridge\": \($0),")
        } ?? manifest
        return try SystemInfo(manifest: Data(text.utf8), appVersion: "1")
    }

    @Test func aManifestWithoutTheFieldHasNoBridge() throws {
        #expect(try info(bridge: nil).mediaBridge == nil)
    }

    @Test func theFieldIsAProtocolVersionFromOneToNine() throws {
        #expect(try info(bridge: "1").mediaBridge == 1)
        #expect(try info(bridge: "9").mediaBridge == 9)
        for odd in ["0", "10", "-1", "1.5", "true", "false", "\"1\"", "null", "[1]", "{}"] {
            #expect(try info(bridge: odd).mediaBridge == nil, "\(odd)")
        }
    }

    @Test func noPassthroughOnAnImageWithoutTheBridge() throws {
        // The image of today: nothing is offered, whatever the client speaks.
        #expect(!MediaPassthrough.isOffered(imageBridge: nil, clientVersions: 1...1))
        #expect(!MediaPassthrough.isOffered(system: try info(bridge: nil)))
    }

    @Test func noPassthroughWithoutAClientForTheImagesVersion() {
        #expect(!MediaPassthrough.isOffered(imageBridge: 1, clientVersions: nil))
        #expect(!MediaPassthrough.isOffered(imageBridge: 2, clientVersions: 1...1))
        #expect(MediaPassthrough.isOffered(imageBridge: 1, clientVersions: 1...1))
        #expect(MediaPassthrough.isOffered(imageBridge: 2, clientVersions: 1...3))
    }

    @Test func thisBuildSpeaksTheToolsProtocolSoAnImageThatHasItIsPassedThrough() throws {
        #expect(MediaPassthrough.clientVersions == MediaBridgeProtocol.versions)
        #expect(MediaPassthrough.clientVersions == 1...1)
        #expect(MediaPassthrough.isOffered(system: try info(bridge: "1")))
        // The image of today, and one whose tool speaks a version this build does not.
        #expect(!MediaPassthrough.isOffered(system: try info(bridge: nil)))
        #expect(!MediaPassthrough.isOffered(system: try info(bridge: "2")))
    }

    @Test func pauseIsOfferedEverywhereAndMediaWhereItIsPassedThrough() {
        #expect(BackgroundModeOffer(mediaPassthrough: false, availability: .on).modes == [.pause])
        #expect(BackgroundModeOffer(mediaPassthrough: true, availability: .on).modes == [.pause, .media])
    }

    @Test func theRowShowsOnlyWhereThereIsAChoice() {
        #expect(!BackgroundModeOffer(mediaPassthrough: false, availability: .on).isChoice)
        #expect(BackgroundModeOffer(mediaPassthrough: true, availability: .on).isChoice)
    }

    @Test func aStoredChoiceThatDoesNotWorkIsPauseAndIsKept() {
        let without = BackgroundModeOffer(mediaPassthrough: false, availability: .on)
        let with = BackgroundModeOffer(mediaPassthrough: true, availability: .on)
        // The default choice of a guest, on an image that cannot keep media.
        #expect(Guest(cores: 2, memoryMiB: 1536, capacityGiB: 8).background == .media)
        for stored in BackgroundMode.allCases {
            #expect(without.effective(stored) == .pause)
        }
        #expect(with.effective(.media) == .media)
        #expect(with.effective(.pause) == .pause)
        // Not offered yet: in force as Pause until their step lands.
        #expect(with.effective(.pictureInPicture) == .pause)
    }

    // MARK: The launch can turn the modes off

    @Test func onlyTheLaunchValueOffTurnsTheModesOff() {
        #expect(!BackgroundModeAvailability.off.isOn)
        #expect(BackgroundModeAvailability.on.isOn)
        #expect(BackgroundModeAvailability(launchValue: "off") == .off)
        for stated in [nil, "", "OFF", "Off", "0", "false", "no", "on", "1", " off", "off ", "off\n"] as [String?] {
            #expect(BackgroundModeAvailability(launchValue: stated) == .on, "\(String(describing: stated))")
        }
    }

    @Test func anOfferThatIsNotToldOffersTheModesWhereTheyWork() {
        #expect(BackgroundModeOffer(mediaPassthrough: true, pictureInPicture: true).modes == [.pause, .media, .pictureInPicture])
        #expect(BackgroundModeOffer(mediaPassthrough: true).modes == [.pause, .media])
        #expect(BackgroundModeOffer(mediaPassthrough: false, pictureInPicture: true).modes == [.pause, .pictureInPicture])
        #expect(BackgroundModeOffer(mediaPassthrough: false).modes == [.pause])
    }

    @Test func withTheModesOffPauseIsTheOnlyChoiceWhateverTheImageAndTheDeviceSupport() {
        for passthrough in [false, true] {
            for pictureInPicture in [false, true] {
                let offer = BackgroundModeOffer(
                    mediaPassthrough: passthrough, pictureInPicture: pictureInPicture, availability: .off)
                let comment = "passthrough \(passthrough), picture in picture \(pictureInPicture)"
                #expect(offer.modes == [.pause], "\(comment)")
                // Home has no row to draw and Settings none.
                #expect(!offer.isChoice, "\(comment)")
                // What a guest stores is not read into behaviour.
                for stored in BackgroundMode.allCases {
                    #expect(offer.effective(stored) == .pause, "\(comment), stored \(stored)")
                }
            }
        }
    }

    @Test func withTheModesOnTheOfferIsWhatItWasBefore() throws {
        let image = BackgroundModeOffer(system: try info(bridge: "1"), pictureInPicture: true, availability: .on)
        #expect(image.modes == [.pause, .media, .pictureInPicture])
        #expect(image.isChoice)
        for stored in BackgroundMode.allCases {
            #expect(image.effective(stored) == stored)
        }
        let without = BackgroundModeOffer(system: try info(bridge: nil), pictureInPicture: false, availability: .on)
        #expect(without.modes == [.pause])
        #expect(try BackgroundModeOffer(system: info(bridge: "1")).modes == [.pause, .media])
    }

    @Test func aStoredChoiceIsNeverChangedByTheOffer() throws {
        // The guest keeps what it stored, whatever was offered.
        #expect(BackgroundMode.default == .media)
        for stored in BackgroundMode.allCases {
            var guest = Guest(cores: 2, memoryMiB: 1536, capacityGiB: 8)
            guest.background = stored
            _ = BackgroundModeOffer(mediaPassthrough: true, pictureInPicture: true, availability: .off).effective(stored)
            let kept = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest))
            #expect(kept.background == stored)
        }
    }
}
