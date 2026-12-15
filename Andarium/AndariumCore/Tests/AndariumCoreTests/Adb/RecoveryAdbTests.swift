// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation
import Testing

@testable import AndariumCore

private struct StubAdbSigner: AdbSigner {
    let signature: Data

    func sign(token: Data) throws -> Data {
        signature + token
    }
}

private func readAdbMessage(from fd: Int32) -> AdbMessage? {
    var headerBytes = Data()
    var buf = [UInt8](repeating: 0, count: AdbWire.headerSize)
    while headerBytes.count < AdbWire.headerSize {
        guard LoopbackGuest.waitReadable(fd) else { return nil }
        let got = Darwin.read(fd, &buf, AdbWire.headerSize - headerBytes.count)
        if got > 0 {
            headerBytes.append(buf, count: got)
        } else {
            return nil
        }
    }
    guard let header = try? AdbMessage.Header(headerBytes) else { return nil }
    var payload = Data()
    if header.length > 0 {
        var pbuf = [UInt8](repeating: 0, count: 64 * 1024)
        while payload.count < header.length {
            guard LoopbackGuest.waitReadable(fd) else { return nil }
            let got = Darwin.read(fd, &pbuf, min(pbuf.count, header.length - payload.count))
            if got > 0 {
                payload.append(pbuf, count: got)
            } else {
                return nil
            }
        }
    }
    return AdbMessage(command: header.command, arg0: header.arg0, arg1: header.arg1, payload: payload)
}

@Suite(.timeLimit(.minutes(1)))
struct RecoveryAdbTests {
    @Test func payloadChecksumSumsBytesAndWritesHeaderOffset16() {
        let payload = Data([0x01, 0x02, 0xFF, 0x10])
        let msg = AdbMessage(command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20, payload: payload)
        #expect(msg.payloadChecksum == 0x01 + 0x02 + 0xFF + 0x10)

        let withoutChecksum = msg.encoded()
        #expect(withoutChecksum.littleEndian32(at: 16) == 0)

        let withChecksum = msg.encoded(includingChecksum: true)
        #expect(withChecksum.littleEndian32(at: 16) == msg.payloadChecksum)
        #expect(withChecksum.dropFirst(AdbWire.headerSize) == payload)
    }

    @Test func recoveryBridgeAuthenticatesWithHostKeyAndPumpsStreams() throws {
        let token = Data((0..<20).map { UInt8($0 + 1) })
        let prefix = Data("SIG:".utf8)
        let signer = StubAdbSigner(signature: prefix)
        let receivedSignature = DataBox()

        let guest = LoopbackGuest { fd in
            guard let cnxn = readAdbMessage(from: fd), cnxn.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd, AdbMessage(command: AdbWire.auth, arg0: AdbWire.authToken, payload: token).encoded())
            guard let auth = readAdbMessage(from: fd),
                  auth.command == AdbWire.auth,
                  auth.arg0 == AdbWire.authSignature
            else { return }
            receivedSignature.set(auth.payload)
            _ = LoopbackGuest.writeAll(
                fd,
                AdbMessage(
                    command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
                    payload: Data("recovery::ro.product.name=fake\0".utf8)
                ).encoded())
            LoopbackGuest.echo(fd)
        }

        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        bridge.setGuestSigner(signer)
        let port = try bridge.start()
        defer { bridge.stop() }

        let client = try Computer(port: port)
        let clientCnxn = AdbMessage(
            command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
            payload: Data((AdbWire.hostBanner + "\0").utf8))
        #expect(client.send(clientCnxn.encoded()))

        let reply = try #require(readAdbMessage(from: client.fd))
        #expect(reply.command == AdbWire.cnxn)
        #expect(String(decoding: reply.payload, as: UTF8.self).hasPrefix("recovery::"))
        #expect(receivedSignature.value == prefix + token)

        let openMsg = AdbMessage(command: AdbWire.open, arg0: 1, arg1: 0, payload: Data("shell:echo ok\0".utf8))
        #expect(client.send(openMsg.encoded()))
        let echoed = try #require(readAdbMessage(from: client.fd))
        #expect(echoed == openMsg)

        client.finishSending()
        #expect(client.sawEnd())
        #expect(eventually { bridge.peerCount == 0 })
    }

    @Test func recoveryBridgePassesThroughMinadbdDirectCnxnInSideloadMode() throws {
        let signer = StubAdbSigner(signature: Data("UNUSED".utf8))
        let guest = LoopbackGuest { fd in
            guard let cnxn = readAdbMessage(from: fd), cnxn.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd,
                AdbMessage(
                    command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
                    payload: Data("sideload::\0".utf8)
                ).encoded())
            LoopbackGuest.echo(fd)
        }

        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        bridge.setGuestSigner(signer)
        let port = try bridge.start()
        defer { bridge.stop() }

        let client = try Computer(port: port)
        let clientCnxn = AdbMessage(
            command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
            payload: Data((AdbWire.hostBanner + "\0").utf8))
        #expect(client.send(clientCnxn.encoded()))

        let reply = try #require(readAdbMessage(from: client.fd))
        #expect(reply.command == AdbWire.cnxn)
        #expect(String(decoding: reply.payload, as: UTF8.self).hasPrefix("sideload::"))

        let ping = AdbMessage(command: AdbWire.write, arg0: 1, arg1: 2, payload: Data("ping".utf8))
        #expect(client.send(ping.encoded()))
        #expect(readAdbMessage(from: client.fd) == ping)
    }

    @Test func recoveryBridgeClosesCleanlyWhenGuestRejectsHostKey() throws {
        let token = Data(repeating: 0xAA, count: 20)
        let signer = StubAdbSigner(signature: Data("BADSIG".utf8))

        let guest = LoopbackGuest { fd in
            guard readAdbMessage(from: fd)?.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd, AdbMessage(command: AdbWire.auth, arg0: AdbWire.authToken, payload: token).encoded())
            guard readAdbMessage(from: fd)?.command == AdbWire.auth else { return }
            // Second AUTH TOKEN indicates the key was rejected.
            _ = LoopbackGuest.writeAll(
                fd, AdbMessage(command: AdbWire.auth, arg0: AdbWire.authToken, payload: token).encoded())
        }

        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        bridge.setGuestSigner(signer)
        let port = try bridge.start()
        defer { bridge.stop() }

        let client = try Computer(port: port)
        #expect(client.send(AdbMessage(
            command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
            payload: Data("host::\0".utf8)).encoded()))
        #expect(client.sawEnd())
        #expect(eventually { bridge.peerCount == 0 })
        bridge.stop()
        #expect(bridge.waitUntilIdle(timeout: .seconds(5)))
    }

    @Test func clearingGuestSignerRestoresTransparentAuthPassthrough() throws {
        let token = Data(repeating: 0x55, count: 20)
        let signer = StubAdbSigner(signature: Data("HOST".utf8))

        let guest = LoopbackGuest { fd in
            guard readAdbMessage(from: fd)?.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd, AdbMessage(command: AdbWire.auth, arg0: AdbWire.authToken, payload: token).encoded())
        }

        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        bridge.setGuestSigner(signer)
        bridge.setGuestSigner(nil)
        let port = try bridge.start()
        defer { bridge.stop() }

        let client = try Computer(port: port)
        #expect(client.send(AdbMessage(
            command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
            payload: Data("host::\0".utf8)).encoded()))

        let challenge = try #require(readAdbMessage(from: client.fd))
        #expect(challenge.command == AdbWire.auth)
        #expect(challenge.arg0 == AdbWire.authToken)
        #expect(challenge.payload == token)
    }

    private func openConnection(transport: any AdbTransport) throws -> AdbConnection {
        let connection = AdbConnection(transport: transport)
        try connection.handshake(signer: nil)
        return connection
    }

    @Test func loopbackOnlyScopeBindsLoopbackAndAcceptsLoopback() throws {
        let token = Data(repeating: 0x3C, count: 20)
        let signer = StubAdbSigner(signature: Data("SIG:".utf8))
        let guest = LoopbackGuest { fd in
            guard let cnxn = readAdbMessage(from: fd), cnxn.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd, AdbMessage(command: AdbWire.auth, arg0: AdbWire.authToken, payload: token).encoded())
            guard let auth = readAdbMessage(from: fd), auth.command == AdbWire.auth else { return }
            _ = LoopbackGuest.writeAll(
                fd,
                AdbMessage(
                    command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
                    payload: Data("recovery::\0".utf8)
                ).encoded())
        }

        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        bridge.setGuestSigner(signer)
        bridge.setBindScope(.loopbackOnly)
        let port = try bridge.start()
        defer { bridge.stop() }

        #expect(bridge.boundAddress == INADDR_LOOPBACK)

        let local = try Computer(port: port)
        #expect(local.send(AdbMessage(
            command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
            payload: Data("host::\0".utf8)).encoded()))
        let reply = try #require(readAdbMessage(from: local.fd))
        #expect(reply.command == AdbWire.cnxn)

        bridge.stop()
        bridge.setBindScope(.allInterfaces)
        _ = try bridge.start()
        #expect(bridge.boundAddress == INADDR_ANY)
    }

    @Test(.enabled(if: LanAddress.current() != nil, "the machine has no local network address"))
    func loopbackOnlyScopeRefusesLanAddress() throws {
        let guest = LoopbackGuest(handler: LoopbackGuest.echo)
        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        bridge.setBindScope(.loopbackOnly)
        let port = try bridge.start()
        defer { bridge.stop() }

        let lan = try #require(LanAddress.current())
        let networkOrder = inet_addr(lan)
        #expect(networkOrder != INADDR_NONE)
        let hostOrder = UInt32(bigEndian: networkOrder)
        #expect(throws: (any Error).self) {
            _ = try Computer(port: port, address: hostOrder)
        }
    }

    // MARK: - RecoveryOperations

    @Test func rebootReturnsAcknowledgedWhenServiceOpensAndClosesCleanly() throws {
        let adbd = FakeAdbd(auth: .off, services: [
            "reboot:": { stream in try stream.close() },
            "reboot:recovery": { stream in try stream.close() },
        ])
        defer { adbd.shutdown() }

        let connection = try openConnection(transport: adbd.client)
        #expect(try RecoveryRebootTarget.reboot(.system, on: connection) == .acknowledged)
        #expect(try RecoveryRebootTarget.reboot(.recovery, on: connection) == .acknowledged)
        #expect(adbd.servicesOpened == ["reboot:", "reboot:recovery"])
    }

    @Test func rebootReturnsConnectionDroppedWhenTransportClosesBeforeAck() throws {
        let guest = LoopbackGuest { fd in
            guard readAdbMessage(from: fd)?.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd,
                AdbMessage(
                    command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
                    payload: Data("recovery::features=shell_v2\0".utf8)
                ).encoded())
            _ = readAdbMessage(from: fd)
        }
        let fd = try guest.openStream()
        let transport = DescriptorTransport(descriptor: fd)
        defer { transport.shutdown() }

        let connection = try openConnection(transport: transport)
        #expect(try RecoveryRebootTarget.reboot(.system, on: connection) == .connectionDropped)
    }

    @Test func powerOffReturnsAcknowledgedWhenShellExitsZero() throws {
        let adbd = FakeAdbd(auth: .off, services: [
            "shell,v2,raw:reboot -p": { stream in
                try stream.send(ShellPacket(id: ShellPacket.exit, data: Data([0])).encoded())
                try stream.close()
            }
        ])
        defer { adbd.shutdown() }

        let connection = try openConnection(transport: adbd.client)
        #expect(try RecoveryPowerOff.powerOff(on: connection) == .acknowledged)
    }

    @Test func powerOffReturnsConnectionDroppedWhenTransportClosesBeforeAck() throws {
        let guest = LoopbackGuest { fd in
            guard readAdbMessage(from: fd)?.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd,
                AdbMessage(
                    command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
                    payload: Data("recovery::features=shell_v2\0".utf8)
                ).encoded())
            _ = readAdbMessage(from: fd)
        }
        let fd = try guest.openStream()
        let transport = DescriptorTransport(descriptor: fd)
        defer { transport.shutdown() }

        let connection = try openConnection(transport: transport)
        #expect(try RecoveryPowerOff.powerOff(on: connection) == .connectionDropped)
    }

    @Test func powerOffDetectsSideloadBannerAndRejectsWithSideloadActive() throws {
        let guest = LoopbackGuest { fd in
            guard readAdbMessage(from: fd)?.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd,
                AdbMessage(
                    command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
                    payload: Data("sideload::\0".utf8)
                ).encoded())
        }
        let fd = try guest.openStream()
        let transport = DescriptorTransport(descriptor: fd)
        defer { transport.shutdown() }

        let connection = try openConnection(transport: transport)
        #expect(throws: RecoveryOperationError.sideloadActive) {
            try RecoveryPowerOff.powerOff(on: connection)
        }
    }

    /// The Recovery log gives the running record's fields, never the "previous session" words, and
    /// masks its kernel output even where the output begins in the middle of a key.
    @Test func recoveryLogGivesTheRunningRecordsFieldsAndMasksItsOutput() throws {
        let record = try #require(
            SessionRecord(
                text: "uml-session 7\nstate running\nend running\nstatus 0\npid 42\nstarted 1700000100\n"
                    + "boot unfinished\nramdisk recovery\nrestarts 2\n"
                    + "memory at 1700000100 footprint 536870912 peak 1073741824 available 268435456\n"
                    + "kernel-output\n_key=QAAAABBBBBCCCCCDDDD== tail\ninit: starting recovery\n"))
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
            appVersion: "1.0 (1)")
        let report = RecoveryLogReport.text(
            appVersion: "1.0", system: system,
            sessionRecord: RecoveryLogReport.sessionSection(record), guestLogs: RecoveryGuestLogs())
        for line in [
            "state: running", "end: running", "boot: unfinished", "ramdisk: recovery", "restarts: 2",
            "memory: 512 MiB, peak 1024 MiB, 256 MiB available", "init: starting recovery",
        ] {
            #expect(report.contains(line), "\(line)")
        }
        #expect(!report.contains("previous session"))
        #expect(!report.contains("QAAAABBBBBCCCCCDDDD"))
    }

    private func recoveryLogReport(_ logs: RecoveryGuestLogs) -> String {
        RecoveryLogReport.text(
            appVersion: "1.0",
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                appVersion: "1.0 (1)"),
            sessionRecord: nil, guestLogs: logs)
    }

    /// The shell command the collection sends, as the service the guest is asked for.
    private var logsService: String { "shell,v2,raw:" + RecoveryGuestLogs.shellCommand }

    /// A file that lacks Recovery's part says why it does, from what the collection itself found:
    /// the sideload banner, a shell that is refused or cut, and a shell that answers with nothing.
    @Test(.timeLimit(.minutes(1))) func collectingInApplyFromAdbModeSaysSo() throws {
        let guest = LoopbackGuest { fd in
            guard readAdbMessage(from: fd)?.command == AdbWire.cnxn else { return }
            _ = LoopbackGuest.writeAll(
                fd,
                AdbMessage(
                    command: AdbWire.cnxn, arg0: AdbWire.version, arg1: 1 << 20,
                    payload: Data("sideload::\0".utf8)
                ).encoded())
        }
        let transport = DescriptorTransport(descriptor: try guest.openStream())
        defer { transport.shutdown() }
        let logs = RecoveryGuestLogs.collect(on: try openConnection(transport: transport))
        #expect(logs == RecoveryGuestLogs(unavailable: .sideload))
        #expect(recoveryLogReport(logs).contains("Recovery is in Apply from ADB mode"))
    }

    @Test(.timeLimit(.minutes(1))) func collectingFromAShellThatIsRefusedOrCutSaysItCouldNotBeRead() throws {
        // Refused: the guest knows no such service.
        let refusing = FakeAdbd(auth: .off, services: [:])
        defer { refusing.shutdown() }
        let refused = RecoveryGuestLogs.collect(on: try openConnection(transport: refusing.client))
        #expect(refused == RecoveryGuestLogs(unavailable: .noAnswer))

        // Cut: the stream ends inside a packet.
        let cutting = FakeAdbd(auth: .off, services: [logsService: { stream in
            let bytes = ShellPacket(id: ShellPacket.stdout, data: Data("=== CMDLINE ===\nro\n".utf8)).encoded()
            try stream.send(bytes.prefix(8))
            try stream.close()
        }])
        defer { cutting.shutdown() }
        let cut = RecoveryGuestLogs.collect(on: try openConnection(transport: cutting.client))
        #expect(cut == RecoveryGuestLogs(unavailable: .noAnswer))

        for logs in [refused, cut] {
            let report = recoveryLogReport(logs)
            #expect(report.contains("could not be read over adb"))
            #expect(!report.contains("Apply from ADB"))
        }
    }

    @Test(.timeLimit(.minutes(1))) func collectingFromAShellThatAnswersNothingSaysTheLogsAreEmptyOrMissing() throws {
        let adbd = FakeAdbd(auth: .off, services: [logsService: { stream in
            try stream.send(ShellPacket(id: ShellPacket.exit, data: Data([0])).encoded())
            try stream.close()
        }])
        defer { adbd.shutdown() }
        let logs = RecoveryGuestLogs.collect(on: try openConnection(transport: adbd.client))
        #expect(logs == RecoveryGuestLogs())
        let report = recoveryLogReport(logs)
        #expect(report.contains("(empty or missing in Recovery)"))
        #expect(!report.contains("Apply from ADB") && !report.contains("could not be read over adb"))
    }

    @Test(.timeLimit(.minutes(1))) func collectingFromAShellThatAnswersGivesTheThreeLogs() throws {
        let adbd = FakeAdbd(auth: .off, services: [logsService: { stream in
            let output = "=== CMDLINE ===\nconsole=ttyAMA0\n\n=== LAST_INSTALL ===\n/cache/x\n\n"
                + "=== RECOVERY_LOG ===\nStarting recovery\n"
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data(output.utf8)).encoded())
            try stream.send(ShellPacket(id: ShellPacket.exit, data: Data([0])).encoded())
            try stream.close()
        }])
        defer { adbd.shutdown() }
        let logs = RecoveryGuestLogs.collect(on: try openConnection(transport: adbd.client))
        #expect(logs.unavailable == nil)
        #expect(logs.commandLine?.contains("console=ttyAMA0") == true)
        #expect(logs.lastInstall?.contains("/cache/x") == true)
        #expect(logs.recoveryLog?.contains("Starting recovery") == true)
        let report = recoveryLogReport(logs)
        #expect(report.contains("Starting recovery") && !report.contains("(empty or missing"))
    }

    @Test func recoveryLogReportSharesStartLogMasking() {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1.0 (1)")
        let logs = RecoveryGuestLogs(
            commandLine: "console=ttyAMA0 androidboot.serialno=SECRET12345 ro.boot.kernarium.adb_key=QAAAABBBBBCCCCCDDDD",
            lastInstall: "/cache/recovery/last_install",
            recoveryLog: """
                wlan0 mac aa:bb:cc:dd:ee:ff partial dd:ee:ff reversed ff:ee:dd:cc:bb:aa
                addr fe80::a8bb:ccff:fedd:eeff%wlan0 iface a8bb:ccff:fedd:eeff
                part uuid 12345678-1234-4abc-8def-123456789abc
                """
        )
        let identifiers = GuestIdentifiers(
            serial: "SECRET12345",
            adbKey: "QAAAABBBBBCCCCCDDDD",
            hardwareAddresses: [[0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF]],
            timeZones: ["America/New_York"],
            bluetoothSalts: []
        )
        let report = RecoveryLogReport.text(
            appVersion: "1.0", system: system,
            sessionRecord: "QAAAABBBBB== tail\nhost serial SECRET12345",
            guestLogs: logs, identifiers: identifiers)
        #expect(!report.contains("SECRET12345"))
        #expect(!report.contains("QAAAABBBBBCCCCCDDDD"))
        #expect(!report.contains("QAAAABBBBB=="))
        #expect(!report.contains("aa:bb:cc:dd:ee:ff"))
        #expect(!report.contains("dd:ee:ff"))
        #expect(!report.contains("ff:ee:dd:cc:bb:aa"))
        #expect(!report.contains("fe80::a8bb:ccff:fedd:eeff"))
        #expect(!report.contains("a8bb:ccff:fedd:eeff"))
        #expect(!report.contains("12345678-1234-4abc-8def-123456789abc"))
        #expect(report.contains("<masked>"))
        #expect(report.contains("<address>"))
        #expect(report.contains("<ipv6>%wlan0"))
        #expect(report.contains("<uuid>"))
    }
}
