// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

struct CapabilitiesTests {
    @Test func theDeviceOffersWhatTheRuntimeDoes() {
        let device = Capabilities.device
        #expect(device.bugReport && device.apkInstall && device.adbOverNetwork && device.guestFiles)
        // The statistics are the runtime's own readings.
        #expect(device.statistics)
        // TalkBack goes through the same adb channel.
        #expect(device.screenReader)
    }

    /// The device and the preview both offer a text message: the device sends
    /// it over vsock to the service of the running image.
    @Test func theDeviceAndThePreviewOfferTextMessages() {
        #expect(Capabilities.device.textMessages)
        #expect(Capabilities.preview.textMessages)
    }

    @Test func installApkIsOfferedInANormalSessionOfARuntimeThatInstalls() {
        let installs = Capabilities.device
        #expect(installs.offersApkInstall(in: .normal))
        // Recovery installs no apps.
        #expect(!installs.offersApkInstall(in: .recovery))
        var without = installs
        without.apkInstall = false
        #expect(!without.offersApkInstall(in: .normal) && !without.offersApkInstall(in: .recovery))
    }

    @Test func thePreviewPretendsToDoEverything() {
        let preview = Capabilities.preview
        #expect(preview.bugReport && preview.apkInstall && preview.adbOverNetwork && preview.guestFiles && preview.textMessages)
        #expect(preview.recoveryActions && preview.recoveryLog)
        #expect(preview.statistics)
        #expect(preview.screenReader)
    }

    @Test func recoveryOptionsDefaultOffUnlessOptedIn() {
        let optedOut = Capabilities(
            adbOverNetwork: true, apkInstall: true, bugReport: true, statistics: true,
            guestFiles: true, textMessages: true, screenReader: true
        )
        #expect(!optedOut.recoveryActions && !optedOut.recoveryLog)
        #expect(!optedOut.offersRecoveryActions(in: .recovery))
        #expect(!optedOut.offersRecoveryLog(in: .recovery))
    }

    @Test func recoveryOptionsAreOfferedInRecoveryModeWhenEnabled() {
        let device = Capabilities.device
        #expect(device.offersRecoveryActions(in: .recovery))
        #expect(device.offersRecoveryLog(in: .recovery))
        #expect(!device.offersRecoveryActions(in: .normal))
        #expect(!device.offersRecoveryLog(in: .normal))

        var disabled = device
        disabled.recoveryActions = false
        disabled.recoveryLog = false
        #expect(!disabled.offersRecoveryActions(in: .recovery))
        #expect(!disabled.offersRecoveryLog(in: .recovery))
    }
}
