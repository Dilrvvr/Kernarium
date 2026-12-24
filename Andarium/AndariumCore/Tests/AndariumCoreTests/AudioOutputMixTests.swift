// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

/// When the guest's playback mixes with other apps' audio (`AudioOutputMix`): every row of its four inputs.
struct AudioOutputMixTests {
    struct Row: Sendable {
        var voiceOver: Bool
        var reader: Bool
        var handingOver: Bool
        var mediaPlays: Bool
        var mix: AudioOutputMix
    }

    static let rows: [Row] = [
        Row(voiceOver: false, reader: false, handingOver: false, mediaPlays: false, mix: .offNow),
        Row(voiceOver: false, reader: false, handingOver: false, mediaPlays: true, mix: .offNow),
        Row(voiceOver: false, reader: false, handingOver: true, mediaPlays: false, mix: .offNow),
        Row(voiceOver: false, reader: false, handingOver: true, mediaPlays: true, mix: .offNow),
        Row(voiceOver: false, reader: true, handingOver: false, mediaPlays: false, mix: .offNow),
        Row(voiceOver: false, reader: true, handingOver: false, mediaPlays: true, mix: .offNow),
        Row(voiceOver: false, reader: true, handingOver: true, mediaPlays: false, mix: .offNow),
        Row(voiceOver: false, reader: true, handingOver: true, mediaPlays: true, mix: .offNow),
        Row(voiceOver: true, reader: false, handingOver: false, mediaPlays: false, mix: .off),
        Row(voiceOver: true, reader: false, handingOver: false, mediaPlays: true, mix: .offNow),
        Row(voiceOver: true, reader: false, handingOver: true, mediaPlays: false, mix: .on),
        Row(voiceOver: true, reader: false, handingOver: true, mediaPlays: true, mix: .offNow),
        Row(voiceOver: true, reader: true, handingOver: false, mediaPlays: false, mix: .on),
        Row(voiceOver: true, reader: true, handingOver: false, mediaPlays: true, mix: .offNow),
        Row(voiceOver: true, reader: true, handingOver: true, mediaPlays: false, mix: .on),
        Row(voiceOver: true, reader: true, handingOver: true, mediaPlays: true, mix: .offNow),
    ]

    @Test func theRowsAreEveryCombination() {
        let inputs = Set(Self.rows.map { [$0.voiceOver, $0.reader, $0.handingOver, $0.mediaPlays] })
        #expect(Self.rows.count == 16)
        #expect(inputs.count == 16)
    }

    @Test(arguments: rows)
    func eachRowHasItsMix(row: Row) {
        let mixes = AudioOutputMix.outputMixes(
            voiceOver: row.voiceOver, reader: row.reader, handingOver: row.handingOver, mediaPlays: row.mediaPlays)
        let mix = AudioOutputMix(
            voiceOver: row.voiceOver, reader: row.reader, handingOver: row.handingOver, mediaPlays: row.mediaPlays)
        #expect(mixes == (row.mix == .on))
        #expect(mix == row.mix)
    }
}
