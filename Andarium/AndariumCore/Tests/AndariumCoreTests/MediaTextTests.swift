// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The sanitiser of the guest's text: bidirectional controls, control
/// characters, white space, length.
struct MediaTextTests {
    private func clean(_ text: String) -> String { MediaText.sanitized(text) }

    @Test func plainTextPassesUnchanged() {
        #expect(clean("Tone") == "Tone")
        #expect(clean("Sigur Rós — Hoppípolla") == "Sigur Rós — Hoppípolla")
        #expect(clean("日本語のタイトル") == "日本語のタイトル")
        #expect(clean("") == "")
    }

    @Test func bidirectionalControlsAreRemoved() {
        // An override that makes "exe.jpg" display as "gpj.exe", and each
        // embedding, override and isolate on its own.
        #expect(clean("evil\u{202E}gpj.exe") == "evilgpj.exe")
        for scalar in [0x202A, 0x202B, 0x202C, 0x202D, 0x202E, 0x2066, 0x2067, 0x2068, 0x2069] {
            let text = "a" + String(Unicode.Scalar(UInt32(scalar))!) + "b"
            #expect(clean(text) == "ab", "U+\(String(scalar, radix: 16))")
        }
        #expect(clean("\u{200E}a\u{200F}b\u{061C}") == "ab")
    }

    @Test func controlCharactersAreRemoved() {
        #expect(clean("a\u{0}b\u{1}c\u{7}d\u{1B}[31me\u{7F}f") == "abcd[31mef")
        #expect(clean("a\u{80}b\u{9F}c") == "abc")
    }

    @Test func whiteSpaceBecomesOneSpaceAndIsTrimmed() {
        #expect(clean("  a \t\n\r b\u{2028}\u{2029}c\u{00A0}\u{3000}d  ") == "a b c d")
        #expect(clean("\n\n\n") == "")
        #expect(clean("a\r\nb") == "a b")
    }

    @Test func otherFormatCharactersAreRemovedButJoinersStay() {
        // Zero-width space, word joiner, byte order mark, soft hyphen, the
        // interlinear annotation marks and the tag characters.
        #expect(clean("a\u{200B}b\u{2060}c\u{FEFF}d\u{00AD}e\u{FFF9}f\u{E0041}\u{E007F}g") == "abcdefg")
        let family = "👨\u{200D}👩\u{200D}👧"
        #expect(clean(family) == family)
        let persian = "می\u{200C}خواهم"
        #expect(clean(persian) == persian)
    }

    @Test func aJoinerThatStartsOrEndsTheTextIsDropped() {
        #expect(clean("\u{200D}a") == "a")
        #expect(clean("a\u{200D}") == "a")
        #expect(clean("a\u{200C} ") == "a")
        #expect(clean("\u{200D}\u{200C}") == "")
        #expect(clean("\u{200B}\u{200D}\u{202E}") == "")
    }

    @Test func textIsNormalisedToNFC() {
        #expect(clean("e\u{301}") == "\u{E9}")
        #expect(clean("\u{E9}") == "\u{E9}")
        #expect(clean("\u{FB01}") == "\u{FB01}")
        #expect(clean("Å") == "\u{C5}")
    }

    @Test func aLongTextIsCutToTwoHundredGraphemeClusters() {
        #expect(clean(String(repeating: "a", count: 200)).count == 200)
        #expect(clean(String(repeating: "a", count: 201)).count == 200)
        #expect(clean(String(repeating: "a", count: 5_000)).count == 200)
        // A cluster counts once: a family emoji is seven scalars.
        let family = "👨\u{200D}👩\u{200D}👧"
        #expect(clean(String(repeating: family, count: 300)).count == 200)
        #expect(clean(String(repeating: "🇯🇵", count: 300)).count == 200)
        // A cut that ends on a space leaves no trailing space.
        let spaced = String(repeating: "a", count: 199) + " bcd"
        #expect(clean(spaced) == String(repeating: "a", count: 199))
    }

    @Test func aFloodOfCombiningMarksIsCut() {
        let flood = "a" + String(repeating: "\u{301}", count: 5_000)
        let out = clean(flood)
        #expect(out.unicodeScalars.count == 1 + MediaText.markRunLimit)
        let two = "a" + String(repeating: "\u{301}", count: 20) + "b" + String(repeating: "\u{300}", count: 3)
        #expect(clean(two).unicodeScalars.count == 2 + MediaText.markRunLimit + 3)
    }

    @Test func marksInterleavedWithJoinersAreStillAFloodAndAreCut() {
        for joiner in ["\u{200D}", "\u{200C}"] {
            let flood = "a" + String(repeating: "\u{301}" + joiner, count: 5_000)
            let out = clean(flood)
            #expect(out.unicodeScalars.count <= 1 + MediaText.markRunLimit, "\(joiner.unicodeScalars.first!.value)")
        }
        // A joiner before a base character still builds an emoji sequence.
        #expect(clean("\u{1F468}\u{200D}\u{1F469}\u{200D}\u{1F467}") == "\u{1F468}\u{200D}\u{1F469}\u{200D}\u{1F467}")
    }

    @Test func spacingMarksCountInTheRun() {
        let flood = "a" + String(repeating: "\u{903}", count: 5_000)
        #expect(clean(flood).unicodeScalars.count == 1 + MediaText.markRunLimit)
        let enclosing = "a" + String(repeating: "\u{20DD}", count: 5_000)
        #expect(clean(enclosing).unicodeScalars.count == 1 + MediaText.markRunLimit)
    }

    @Test func aTextWithNoVisibleContentIsNoText() {
        for text in ["\u{FE0F}", "\u{301}\u{301}", "\u{200D}", "\u{FE0F}\u{200D}\u{FE0F}", "\u{903}", " \u{FE0F} ",
                     "\u{E0100}", "\u{3164}", "\u{115F}\u{1160}", "\u{FFA0}", "\u{2800}", "\u{3164} \u{2800} \u{FE0F}",
                     "\u{34F}", "\u{17B4}"] {
            #expect(MediaText.shown(text) == nil, "\(text.unicodeScalars.map(\.value))")
        }
        #expect(MediaText.shown("a\u{FE0F}") == "a\u{FE0F}")
        #expect(MediaText.shown("\u{3164}A") == "\u{3164}A")
        #expect(MediaText.shown("\u{1F600}") == "\u{1F600}")
    }

    @Test func aHugeInputIsReadOnlyToItsBound() {
        let huge = String(repeating: "x", count: 4_000_000)
        #expect(clean(huge) == String(repeating: "x", count: 200))
        // Past the scalar bound nothing is read: the text that follows a
        // megabyte of spaces is never seen.
        let hidden = String(repeating: " ", count: 100_000) + "late"
        #expect(clean(hidden) == "")
        #expect(clean(String(repeating: "\u{202E}", count: 1_000_000) + "a") == "")
    }

    @Test func nothingLeftIsNoTextAtAll() {
        #expect(MediaText.shown("\u{202E}\u{200B}  \n") == nil)
        #expect(MediaText.shown(nil) == nil)
        #expect(MediaText.shown(" Hi ") == "Hi")
    }

    @Test func theResultCarriesNoCharacterTheCleaningRemoves() {
        var generator = SplitMix(seed: 7)
        for _ in 0..<300 {
            var scalars = String.UnicodeScalarView()
            for _ in 0..<Int(generator.next() % 80) {
                // Mostly the scalars the cleaning acts on, some ordinary text.
                let pool: [UInt32] = [0x0, 0x7, 0xA, 0x85, 0x9F, 0x20, 0x61, 0x200B, 0x200D, 0x200C, 0x202E, 0x2066,
                                      0x2028, 0x301, 0x903, 0xE0041, 0x1F600, 0xFEFF, 0xFFF9]
                let value = pool[Int(generator.next() % UInt64(pool.count))]
                scalars.append(Unicode.Scalar(value)!)
            }
            let out = clean(String(scalars))
            #expect(out.count <= MediaText.graphemeLimit)
            #expect(!out.hasPrefix(" ") && !out.hasSuffix(" ") && !out.contains("  "))
            var run = 0
            for scalar in out.unicodeScalars {
                switch scalar.properties.generalCategory {
                case .nonspacingMark, .spacingMark, .enclosingMark, .format: run += 1
                default: run = 0
                }
                #expect(run <= MediaText.markRunLimit)
                #expect(scalar.properties.generalCategory != .control)
                if scalar.properties.generalCategory == .format {
                    #expect(scalar.value == 0x200D || scalar.value == 0x200C)
                }
                #expect(!(0x202A...0x202E).contains(scalar.value) && !(0x2066...0x2069).contains(scalar.value))
            }
        }
    }
}

/// A small deterministic generator, so a failure repeats.
struct SplitMix {
    var state: UInt64
    init(seed: UInt64) { state = seed }
    mutating func next() -> UInt64 {
        state &+= 0x9E37_79B9_7F4A_7C15
        var z = state
        z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
        z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
        return z ^ (z >> 31)
    }
}
