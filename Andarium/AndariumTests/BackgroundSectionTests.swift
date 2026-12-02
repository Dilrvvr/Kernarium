// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Home's Background section as the application draws it and VoiceOver reads
/// it: one row, "When you leave", with the choice in force as its value and
/// its note under the panel, on an image that passes Android's media through;
/// no section on an image that does not. SwiftUI publishes its accessibility
/// elements only while application accessibility is on (the Simulator
/// preference `ApplicationAccessibilityEnabled`, as `Kernarium/scripts/
/// run-ios-simulator-tests.sh` sets it).
@MainActor
@Suite(.serialized)
struct BackgroundSectionTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func model(
        mediaBridge: Int? = nil, offered: Bool? = nil, background: BackgroundMode = .default,
        pictureInPicture: Bool = false, modes: BackgroundModeAvailability? = nil
    ) -> (AppModel, StubDriver) {
        var host = host
        host.supportsPictureInPicture = pictureInPicture
        var guest = Guest.fresh(on: host)
        guest.background = background
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                mediaBridge: mediaBridge, appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.launchApplied = true
        // The rows of the section run with the modes as a launch has them
        // unless it turns them off; the rows of the modes off say so.
        if let modes { model.backgroundModes = modes }
        if let offered { model.mediaPassthroughOffered = offered }
        return (model, driver)
    }

    private func nodes(in node: NSObject, depth: Int = 0) -> [NSObject] {
        guard depth < 64 else { return [] }
        var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
        if let view = node as? UIView { children += view.subviews }
        return [node] + children.flatMap { nodes(in: $0, depth: depth + 1) }
    }

    /// The labels and values of the section once it has laid out, after the
    /// label `expected` is there, or after the layout had its time when none
    /// is expected.
    private func read(_ model: AppModel, expecting expected: String?, in lease: HostWindow.Lease) async throws
        -> (labels: [String], values: [String: String])
    {
        let controller = UIHostingController(rootView: BackgroundSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        var labels: [String] = []
        var values: [String: String] = [:]
        let deadline = ContinuousClock.now + .seconds(expected == nil ? 1 : 10)
        repeat {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            let found = nodes(in: controller.view)
            labels = found.compactMap(\.accessibilityLabel)
            values = [:]
            for node in found {
                if let label = node.accessibilityLabel, let value = node.accessibilityValue { values[label] = value }
            }
            if let expected, labels.contains(expected) { break }
            try await Task.sleep(for: .milliseconds(50))
        } while ContinuousClock.now < deadline
        return (labels, values)
    }

    @Test func theMediaChoiceIsTheDefaultAndItsNoteIsUnderThePanel() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model(offered: true)
        let section = try await read(model, expecting: "When you leave", in: lease)
        #expect(section.labels.contains("Background"), "\(section.labels)")
        #expect(section.values["When you leave"] == "Keep media playing", "\(section.values)")
        #expect(section.labels.contains(BackgroundWords.note(.media)), "\(section.labels)")
    }

    @Test func pauseIsShownWhenItIsTheChoice() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model(offered: true, background: .pause)
        let section = try await read(model, expecting: "When you leave", in: lease)
        #expect(section.values["When you leave"] == "Pause Android", "\(section.values)")
        #expect(section.labels.contains(BackgroundWords.note(.pause)), "\(section.labels)")
    }

    @Test func aModeThatTheDeviceDoesNotOfferIsShownAsPause() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model(offered: true, background: .pictureInPicture)
        let section = try await read(model, expecting: "When you leave", in: lease)
        #expect(section.values["When you leave"] == "Pause Android", "\(section.values)")
    }

    @Test func anImageWithoutTheMediaReaderHasNoSection() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model(mediaBridge: nil)
        #expect(!model.mediaPassthroughOffered)
        let section = try await read(model, expecting: nil, in: lease)
        #expect(!section.labels.contains("Background"), "\(section.labels)")
        #expect(!section.labels.contains("When you leave"), "\(section.labels)")
    }

    @Test func aReaderOfAProtocolVersionTheClientDoesNotSpeakHasNoSection() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        // The release's own manifest says the image carries a reader of a later
        // version, and nothing is offered that this client cannot speak to.
        let (model, _) = model(mediaBridge: MediaBridgeProtocol.version + 1)
        #expect(!model.mediaPassthroughOffered)
        let section = try await read(model, expecting: nil, in: lease)
        #expect(!section.labels.contains("Background"), "\(section.labels)")
        #expect(!section.labels.contains("When you leave"), "\(section.labels)")
    }

    @Test func aReaderOfTheVersionTheClientSpeaksHasTheSection() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model(mediaBridge: MediaBridgeProtocol.version)
        #expect(model.mediaPassthroughOffered)
        let section = try await read(model, expecting: "When you leave", in: lease)
        #expect(section.labels.contains("Background"), "\(section.labels)")
        #expect(section.values["When you leave"] == "Keep media playing", "\(section.values)")
    }

    @Test func aChoiceIsStoredAtOnceAndKeptForTheNextEdge() {
        let (model, driver) = model(offered: true)
        #expect(model.backgroundOffer.modes == [.pause, .media])
        model.setBackgroundMode(.pause)
        #expect(model.guest?.background == .pause)
        #expect(driver.savedGuest?.background == .pause)
        #expect(BackgroundModeOffer(mediaPassthrough: true, availability: .on).effective(.pause) == .pause)
    }

    @Test func theChoiceDoesNothingWithoutAGuestOrWhenItIsTheSame() {
        let (model, driver) = model(offered: true)
        model.setBackgroundMode(.media)
        #expect(driver.savedGuest == nil)
        model.guest = nil
        model.setBackgroundMode(.pause)
        #expect(model.guest == nil)
    }

    // MARK: Picture in Picture

    @Test func aDeviceThatSupportsItOffersAllThreeChoices() {
        let (model, _) = model(offered: true, pictureInPicture: true)
        #expect(model.backgroundOffer.modes == [.pause, .media, .pictureInPicture])
        #expect(model.backgroundModeInForce == .media)
        // Without the media reader the choices are the two that need none.
        let (bare, _) = self.model(mediaBridge: nil, pictureInPicture: true)
        #expect(bare.backgroundOffer.modes == [.pause, .pictureInPicture])
        #expect(bare.backgroundOffer.isChoice)
    }

    @Test func aDeviceWithoutItShowsTheTwoThereWere() {
        let (model, _) = model(offered: true)
        #expect(model.backgroundOffer.modes == [.pause, .media])
        // A stored choice the device cannot offer is in force as Pause and is kept.
        model.guest?.background = .pictureInPicture
        #expect(model.backgroundModeInForce == .pause)
        #expect(model.guest?.background == .pictureInPicture)
    }

    // MARK: A change of the choice while Android runs (Settings has Home's row)

    @Test func aChoiceWhileAndroidRunsTellsTheRuntimeWhatIsInForceNowAndOnlyThen() {
        let (model, driver) = model(offered: true, pictureInPicture: true)
        model.phase = .running(.normal)
        for mode in [BackgroundMode.pictureInPicture, .pause, .media] {
            model.setBackgroundMode(mode)
        }
        #expect(driver.backgroundModeChanges == 3)
        // The same choice again changes nothing.
        model.setBackgroundMode(.media)
        #expect(driver.backgroundModeChanges == 3)
    }

    @Test func aChoiceTheDeviceOrTheImageDoesNotOfferChangesNothingInForce() {
        // A device without Picture in Picture: the choice is stored all the same
        // and Pause stays in force.
        let (model, driver) = model(offered: true, background: .pause)
        model.phase = .running(.normal)
        model.setBackgroundMode(.pictureInPicture)
        #expect(model.guest?.background == .pictureInPicture, "the choice is stored all the same")
        #expect(model.backgroundModeInForce == .pause)
        #expect(driver.backgroundModeChanges == 0)
    }

    // MARK: The launch can turn the modes off

    /// With the modes off Pause is the only mode, so Home has no Background
    /// section, whatever the image passes through, the device supports and the
    /// guest stored.
    @Test func withTheModesOffHomeHasNoBackgroundSection() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        for stored in BackgroundMode.allCases {
            let (model, _) = model(offered: true, background: stored, pictureInPicture: true, modes: .off)
            #expect(model.backgroundOffer.modes == [.pause], "\(stored)")
            #expect(!model.backgroundOffer.isChoice, "\(stored)")
            let section = try await read(model, expecting: nil, in: lease)
            #expect(!section.labels.contains("Background"), "\(stored): \(section.labels)")
            #expect(!section.labels.contains("When you leave"), "\(stored): \(section.labels)")
            for mode in BackgroundMode.allCases {
                #expect(!section.labels.contains(BackgroundWords.note(mode)), "\(stored): \(section.labels)")
            }
        }
    }

    @Test func withTheModesOffNoStoredChoiceIsInForceOrChanged() {
        for stored in BackgroundMode.allCases {
            let (model, driver) = model(offered: true, background: stored, pictureInPicture: true, modes: .off)
            model.phase = .running(.normal)
            #expect(model.backgroundModeInForce == .pause, "\(stored)")
            for mode in BackgroundMode.allCases {
                model.setBackgroundMode(mode)
            }
            // What the guest stored stays as it is, on screen and on disk.
            #expect(model.guest?.background == stored, "\(stored)")
            #expect(driver.savedGuest == nil, "\(stored)")
            #expect(driver.backgroundModeChanges == 0, "\(stored)")
        }
    }

    @Test func byDefaultTheSectionAndTheModesAreOffered() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model(offered: true, pictureInPicture: true)
        #expect(model.backgroundModes == .on)
        #expect(model.backgroundOffer.modes == [.pause, .media, .pictureInPicture])
        #expect(model.backgroundModeInForce == .media)
        let section = try await read(model, expecting: "When you leave", in: lease)
        #expect(section.labels.contains("Background"), "\(section.labels)")
        #expect(section.values["When you leave"] == "Keep media playing", "\(section.values)")
    }
}
