// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// What the events stream says (`AndroidTurnEvents`): which lines ask for a read, how a stream's bytes become lines,
/// and the stream itself over a scripted adbd. The lines are the ones the accepted release wrote when its display
/// turned (every `configuration_changed` line of a run through all four rotations).
struct AndroidTurnEventsTests {
    /// The two masks a turn carried: the window configuration with the orientation and screen size (a turn between
    /// portrait and landscape), and the window configuration alone (a turn to the opposite side).
    static let portraitToLandscape = "         1797447540.020   581   605 I configuration_changed: 536872064"
    static let halfTurn = "         1797447543.148   581   605 I configuration_changed: 536870912"

    @Test func aTurnsLineCarriesTheMask() {
        #expect(AndroidTurnEvents.mask(in: Self.portraitToLandscape) == 0x2000_0480)
        #expect(AndroidTurnEvents.mask(in: Self.halfTurn) == 0x2000_0000)
    }

    @Test func aLineWithTheWindowConfigurationBitAsksForARead() {
        #expect(AndroidTurnEvents.asksForRead(Self.portraitToLandscape))
        #expect(AndroidTurnEvents.asksForRead(Self.halfTurn))
    }

    @Test func aChangeThatIsNotTheWindowsAsksForNothing() {
        // The font scale (0x40000000) and the locale (0x4): other changes of Android's global configuration.
        let font = "1797447540.020   581   605 I configuration_changed: 1073741824"
        let locale = "1797447540.020   581   605 I configuration_changed: 4"
        #expect(AndroidTurnEvents.mask(in: font) == 0x4000_0000)
        #expect(!AndroidTurnEvents.asksForRead(font))
        #expect(!AndroidTurnEvents.asksForRead(locale))
    }

    @Test func aNegativeMaskIsTheBitsOfItsSignedNumber() {
        // The events log writes a 32-bit signed number: the asset paths bit (0x80000000) with the window one.
        let line = "1797447540.020   581   605 I configuration_changed: -1610612736"
        #expect(AndroidTurnEvents.mask(in: line) == 0xA000_0000)
        #expect(AndroidTurnEvents.asksForRead(line))
    }

    @Test(arguments: [
        "", "--------- beginning of events",
        "1797447540.020   581   684 I am_freeze: [1427,android.process.acore]",
        "1797447540.020   581   605 I configuration_changed: ",
        "1797447540.020   581   605 I configuration_changed: x",
        "1797447540.020   581   605 I configuration_changed: 99999999999999",
        "1797447540.020   581   605 I not_configuration_changed: 536870912",
        "1797447540.020   581   605 I configuration_changed 536870912",
    ])
    func noiseIsNoMaskAndAsksForNothing(line: String) {
        #expect(AndroidTurnEvents.mask(in: line) == nil)
        #expect(!AndroidTurnEvents.asksForRead(line))
    }

    @Test func theCommandIsTheFormTheDesignTested() {
        #expect(AndroidTurnEvents.command == "logcat -b events -T 1 -v epoch -s configuration_changed")
    }

    // MARK: Lines out of bytes

    @Test func aLineThatArrivesInPiecesIsOneLine() {
        var reader = AndroidTurnLineReader()
        #expect(reader.feed(Data("1797447540.020   581   605 I config".utf8)).isEmpty)
        #expect(reader.feed(Data("uration_changed: 5368".utf8)).isEmpty)
        let lines = reader.feed(Data("72064\n".utf8))
        #expect(lines == [Self.portraitToLandscape.trimmingCharacters(in: .whitespaces)])
    }

    @Test func severalLinesInOneChunkAreSeveralLines() {
        var reader = AndroidTurnLineReader()
        let lines = reader.feed(Data("a\r\nb\n\nc\n".utf8))
        #expect(lines == ["a", "b", "c"])
    }

    @Test func aLineThatNeverEndsIsDroppedAtItsLimit() {
        var reader = AndroidTurnLineReader()
        let long = Data(repeating: UInt8(ascii: "x"), count: AndroidTurnLineReader.limit + 10)
        #expect(reader.feed(long).isEmpty)
        // Its tail is not a line of its own: the one after the newline is.
        #expect(reader.feed(Data("tail\nnext\n".utf8)) == ["next"])
    }

    @Test func bytesThatAreNotTextAreALineOfReplacementCharacters() {
        var reader = AndroidTurnLineReader()
        let lines = reader.feed(Data([0xFF, 0xFE, 0x0A]))
        #expect(lines.count == 1)
        #expect(AndroidTurnEvents.mask(in: lines[0]) == nil)
    }

    // MARK: The stream

    private func shell(_ id: UInt8, _ text: String) -> Data {
        ShellPacket(id: id, data: Data(text.utf8)).encoded()
    }

    private func connected(_ adbd: FakeAdbd) throws -> AdbConnection {
        let connection = AdbConnection(transport: adbd.client)
        try connection.handshake(signer: nil)
        return connection
    }

    private static let service = "shell,v2,raw:\(AndroidTurnEvents.command)"

    @Test func theStreamOpensTheEventsCommandAndGivesEachLineThatAsksForARead() throws {
        let adbd = FakeAdbd(services: [
            Self.service: { [self] stream in
                try stream.send(shell(ShellPacket.stdout, "--------- beginning of events\n"))
                try stream.send(shell(ShellPacket.stdout, Self.portraitToLandscape + "\n"))
                try stream.send(shell(ShellPacket.stdout, "1797447540.020   581   605 I configuration_changed: 4\n"))
                try stream.send(shell(ShellPacket.stdout, Self.halfTurn + "\n"))
            }
        ])
        defer { adbd.shutdown() }
        var opened = 0
        var asked = 0
        try AndroidTurnStream.run(on: try connected(adbd), opened: { opened += 1 }, line: { asked += 1 })
        #expect(adbd.servicesOpened == [Self.service])
        #expect(opened == 1)
        #expect(asked == 2)
    }

    @Test func aStreamThatEndsIsTheGuestStopping() throws {
        let adbd = FakeAdbd(services: [Self.service: { _ in }])
        defer { adbd.shutdown() }
        // The stream the guest closes is a return, not an error: the caller reads the end as a lost stream.
        try AndroidTurnStream.run(on: try connected(adbd), opened: {}, line: {})
    }

    @Test func aStreamThatEndsInsideAPacketIsCut() throws {
        let adbd = FakeAdbd(services: [
            Self.service: { [self] stream in
                try stream.send(shell(ShellPacket.stdout, "x\n").prefix(6))
            }
        ])
        defer { adbd.shutdown() }
        #expect(throws: AdbError.self) {
            try AndroidTurnStream.run(on: try connected(adbd), opened: {}, line: {})
        }
    }

    @Test func theCommandsOwnExitEndsTheStream() throws {
        let adbd = FakeAdbd(services: [
            Self.service: { [self] stream in
                try stream.send(shell(ShellPacket.stdout, Self.halfTurn + "\n"))
                try stream.send(shell(ShellPacket.exit, "\u{1}"))
            }
        ])
        defer { adbd.shutdown() }
        var asked = 0
        try AndroidTurnStream.run(on: try connected(adbd), opened: {}, line: { asked += 1 })
        #expect(asked == 1)
    }

    @Test func standardErrorIsNotAnEvent() throws {
        let adbd = FakeAdbd(services: [
            Self.service: { [self] stream in
                try stream.send(shell(ShellPacket.stderr, Self.halfTurn + "\n"))
            }
        ])
        defer { adbd.shutdown() }
        var asked = 0
        try AndroidTurnStream.run(on: try connected(adbd), opened: {}, line: { asked += 1 })
        #expect(asked == 0)
    }
}
