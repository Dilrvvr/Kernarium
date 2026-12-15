// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import GuestHostCore
import Testing
@testable import Kernarium

/// When the application's guest has a stylus and when the Pencil reaches it:
/// an iPad's own Pencil only, and not while the application is resigning or
/// the guest being resumed has its input off. The runtime is not involved; the
/// state's phase says what the guest would have been told.
@MainActor
struct StylusLauncherTests {
    private func session(_ directory: URL) -> BackgroundSession {
        BackgroundSession(marker: BackgroundMarker(url: directory.appendingPathComponent("marker.json")))
    }

    private func launcher(
        hasStylusDevice: Bool = true, applicationActive: Bool = true, session: BackgroundSession
    ) -> EmulatorLauncher {
        EmulatorLauncher(
            configuration: .load(), deliverStop: { _ in },
            hasStylusDevice: hasStylusDevice, applicationActive: applicationActive, session: session)
    }

    private let inside = GuestStylusPose(x: 16384, y: 16384, force: 1, maximumForce: 4)

    // MARK: Devices

    @Test(arguments: [
        (device: "iPad", isPad: true, onMac: false, onVision: false, hasStylus: true),
        (device: "iPhone", isPad: false, onMac: false, onVision: false, hasStylus: false),
        (device: "iPad app on a Mac", isPad: true, onMac: true, onVision: false, hasStylus: false),
        (device: "iPad app on a Vision Pro", isPad: true, onMac: false, onVision: true, hasStylus: false),
    ])
    func onlyAnIPadsOwnPencilIsAGuestStylus(
        _ host: (device: String, isPad: Bool, onMac: Bool, onVision: Bool, hasStylus: Bool)
    ) throws {
        let directory = try makeScratchDirectory("stylus-launcher")
        defer { try? FileManager.default.removeItem(at: directory) }
        let has = GuestApplicationHost.hasStylusDevice(
            isPad: host.isPad, isiOSAppOnMac: host.onMac, isiOSAppOnVision: host.onVision)
        #expect(has == host.hasStylus, "\(host.device)")
        // The launcher's stylus is what the rule says, and the run asks the
        // runtime for it only then.
        let subject = launcher(hasStylusDevice: has, session: session(directory))
        #expect((subject.stylus != nil) == host.hasStylus, "\(host.device)")
    }

    // MARK: Admission

    @Test func theRunOpensTheStylusAndTheApplicationsResigningShutsIt() throws {
        let directory = try makeScratchDirectory("stylus-launcher")
        defer { try? FileManager.default.removeItem(at: directory) }
        let subject = launcher(session: session(directory))
        let stylus = try #require(subject.stylus)
        #expect(!stylus.isActive, "before a run")
        _ = subject.runBegan()
        #expect(stylus.isActive)
        let owner = stylus.attach()
        stylus.hoverChanged(owner, pose: inside)
        #expect(stylus.phase == .hover)
        // Resigning ends what the Pencil held, and the hover UIKit still
        // reports afterwards goes nowhere until the application is active.
        subject.applicationActiveChanged(false)
        #expect(!stylus.isActive)
        #expect(stylus.phase == .out)
        stylus.hoverChanged(owner, pose: inside)
        #expect(stylus.phase == .out, "a late hover change after the resign")
        subject.applicationActiveChanged(true)
        #expect(stylus.isActive)
        stylus.hoverChanged(owner, pose: inside)
        #expect(stylus.phase == .hover)
    }

    @Test func aGuestBeingResumedTakesNoStrokeAndTheNextOneAfterItDoes() throws {
        let directory = try makeScratchDirectory("stylus-launcher")
        defer { try? FileManager.default.removeItem(at: directory) }
        let background = session(directory)
        let subject = launcher(applicationActive: false, session: background)
        let stylus = try #require(subject.stylus)
        _ = subject.runBegan()
        #expect(!stylus.isActive, "the application is not active yet")
        let owner = stylus.attach()
        // The return from a quiesce: the resume starts at the foreground edge,
        // before the application is active, and runs on.
        background.guestResumeStarted()
        subject.applicationActiveChanged(true)
        #expect(!stylus.isActive, "active, but the guest's input ring is still off")
        // A tap while the guest is resuming is not the guest's: it would be
        // discarded with the ring.
        stylus.touchBegan(owner, touch: 1, pose: inside)
        #expect(stylus.phase == .out)
        stylus.touchEnded(owner, touch: 1, pose: inside)
        #expect(stylus.phase == .out)
        background.guestResumeFinished()
        #expect(stylus.isActive)
        stylus.touchBegan(owner, touch: 2, pose: inside)
        #expect(stylus.phase == .contact)
        stylus.touchEnded(owner, touch: 2, pose: inside)
        #expect(stylus.phase == .out)
    }

    @Test func aResumeThatStartsDuringAStrokeEndsIt() throws {
        let directory = try makeScratchDirectory("stylus-launcher")
        defer { try? FileManager.default.removeItem(at: directory) }
        let background = session(directory)
        let subject = launcher(session: background)
        let stylus = try #require(subject.stylus)
        _ = subject.runBegan()
        let owner = stylus.attach()
        stylus.touchBegan(owner, touch: 1, pose: inside)
        #expect(stylus.phase == .contact)
        background.guestResumeStarted()
        #expect(stylus.phase == .out)
        #expect(!stylus.isActive)
        background.guestResumeFinished()
        #expect(stylus.isActive)
    }

    @Test func theSerialConsoleInFrontTakesNoPencilAndAHoverCallbackBehindItReachesNothing() throws {
        let directory = try makeScratchDirectory("stylus-launcher")
        defer { try? FileManager.default.removeItem(at: directory) }
        let subject = launcher(session: session(directory))
        let stylus = try #require(subject.stylus)
        _ = subject.runBegan()
        let owner = stylus.attach()
        stylus.hoverChanged(owner, pose: inside)
        #expect(stylus.phase == .hover)
        subject.displayCoveredChanged(true)
        #expect(!stylus.isActive)
        #expect(stylus.phase == .out, "what the display held ends at the switch")
        // The hover recogniser may still say the Pencil moved.
        stylus.hoverChanged(owner, pose: inside)
        #expect(stylus.phase == .out, "a late hover change behind the console")
        stylus.touchBegan(owner, touch: 1, pose: inside)
        #expect(stylus.phase == .out)
        subject.displayCoveredChanged(false)
        #expect(stylus.isActive)
        stylus.hoverChanged(owner, pose: inside)
        #expect(stylus.phase == .hover, "the framebuffer takes the Pencil again")
    }

    @Test func aRunThatEndsAndOneHeldForSpaceLeaveNoStylus() throws {
        let directory = try makeScratchDirectory("stylus-launcher")
        defer { try? FileManager.default.removeItem(at: directory) }
        let subject = launcher(session: session(directory))
        let stylus = try #require(subject.stylus)
        _ = subject.runBegan()
        subject.spacePauseChanged(true)
        #expect(!stylus.isActive)
        subject.spacePauseChanged(false)
        #expect(stylus.isActive)
        subject.finished(result: 0)
        #expect(!stylus.isActive)
    }
}
