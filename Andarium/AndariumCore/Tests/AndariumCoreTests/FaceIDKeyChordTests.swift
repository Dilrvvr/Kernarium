// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

/// What Android sees of the keys while the control for Face ID is up, and what is the control's.
struct FaceIDKeyChordTests {
    private let command: UInt32 = 0xE3
    private let rightCommand: UInt32 = 0xE7
    private let shift: UInt32 = 0xE1
    private let returnKey = FaceIDKeyChord.returnUsage
    private let letterA: UInt32 = 0x04

    private struct Seen: Equatable {
        var usage: UInt32
        var pressed: Bool
    }

    private final class Rig {
        var claimed = true
        /// The showing the control that can take a tap carries now.
        var shown = 1
        var android: [Seen] = []
        var uses = 0
        /// The showing each tap of the control named.
        var used: [Int] = []
        lazy var chord = FaceIDKeyChord(
            deliver: { [weak self] in self?.android.append(Seen(usage: $0, pressed: $1)) },
            claims: { [weak self] in self.flatMap { $0.claimed ? $0.shown : nil } },
            use: { [weak self] in
                self?.uses += 1
                self?.used.append($0)
            })

        func press(_ usages: UInt32...) { for usage in usages { chord.key(usage: usage, pressed: true) } }
        func release(_ usages: UInt32...) { for usage in usages { chord.key(usage: usage, pressed: false) } }
    }

    @Test func commandReturnWhileClaimedIsTheControlsAndAndroidSeesNothing() {
        let rig = Rig()
        rig.press(command, returnKey)
        #expect(rig.uses == 1)
        rig.release(returnKey, command)
        #expect(rig.android.isEmpty)
        #expect(rig.uses == 1)
    }

    @Test func aChordNamesTheControlThatWasUpWhenCommandWentDownNotTheOneThereWhenReturnComes() {
        let rig = Rig()
        rig.press(command)
        // Android withdrew the scan and asked another between the two keys: the control is another showing now.
        rig.shown = 2
        rig.press(returnKey)
        #expect(rig.used == [1], "the tap is for the control the person had before them; the model refuses it now")
        rig.release(returnKey, command)
        #expect(rig.android.isEmpty, "Android sees neither key")
    }

    @Test func theFirstCommandOfTwoNamesTheControl() {
        let rig = Rig()
        rig.press(command)
        rig.shown = 2
        rig.press(rightCommand, returnKey)
        #expect(rig.used == [1])
    }

    @Test func aFurtherReturnUnderTheSameCommandNamesTheControlThatIsThereThen() {
        let rig = Rig()
        rig.press(command, returnKey)
        rig.release(returnKey)
        // The scan missed and Android asked again: the next try is another showing, and the person taps once more.
        rig.shown = 2
        rig.press(returnKey)
        rig.release(returnKey, command)
        #expect(rig.used == [1, 2])
        #expect(rig.android.isEmpty)
    }

    @Test func eachChordNamesItsOwnControl() {
        let rig = Rig()
        rig.press(command, returnKey)
        rig.release(returnKey, command)
        rig.shown = 2
        rig.press(command, returnKey)
        rig.release(returnKey, command)
        #expect(rig.used == [1, 2])
        #expect(rig.android.isEmpty)
    }

    @Test func eitherCommandKeyDoesIt() {
        let rig = Rig()
        rig.press(rightCommand, returnKey)
        rig.release(returnKey, rightCommand)
        #expect(rig.uses == 1)
        #expect(rig.android.isEmpty)
    }

    @Test func withNothingClaimedEveryKeyGoesStraightToAndroidInOrder() {
        let rig = Rig()
        rig.claimed = false
        rig.press(command, returnKey)
        rig.release(returnKey, command)
        #expect(rig.uses == 0)
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: returnKey, pressed: true),
                Seen(usage: returnKey, pressed: false), Seen(usage: command, pressed: false),
            ])
    }

    @Test func aReturnWithNoCommandIsAndroidsEvenWhileClaimed() {
        let rig = Rig()
        rig.press(returnKey)
        rig.release(returnKey)
        #expect(rig.uses == 0)
        #expect(rig.android == [Seen(usage: returnKey, pressed: true), Seen(usage: returnKey, pressed: false)])
    }

    @Test func anotherKeyUnderCommandSendsCommandFirstAndThenItself() {
        let rig = Rig()
        rig.press(command, letterA)
        rig.release(letterA, command)
        #expect(rig.uses == 0)
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: letterA, pressed: true),
                Seen(usage: letterA, pressed: false), Seen(usage: command, pressed: false),
            ])
    }

    @Test func aModifierBetweenCommandAndReturnIsAndroidsAndTheReturnWithItToo() {
        let rig = Rig()
        rig.press(command, shift, returnKey)
        rig.release(returnKey, shift, command)
        #expect(rig.uses == 0, "Command-Shift-Return is no tap of the control")
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: shift, pressed: true),
                Seen(usage: returnKey, pressed: true), Seen(usage: returnKey, pressed: false),
                Seen(usage: shift, pressed: false), Seen(usage: command, pressed: false),
            ])
    }

    @Test func aLoneTapOfCommandIsAndroidsAfterAll() {
        let rig = Rig()
        rig.press(command)
        #expect(rig.android.isEmpty, "held back until the next key says what it is for")
        rig.release(command)
        #expect(rig.android == [Seen(usage: command, pressed: true), Seen(usage: command, pressed: false)])
        #expect(rig.uses == 0)
    }

    @Test func aChordThatTookItsReturnLeavesNoTapOfCommandForAndroid() {
        let rig = Rig()
        rig.press(command, returnKey)
        rig.release(command, returnKey)
        #expect(rig.android.isEmpty)
        #expect(rig.uses == 1)
    }

    @Test func aSecondReturnUnderTheSameCommandIsStillTheControlsButNoSecondTap() {
        let rig = Rig()
        rig.press(command, returnKey)
        rig.release(returnKey)
        rig.claimed = false
        rig.press(returnKey)
        rig.release(returnKey, command)
        #expect(rig.uses == 1)
        #expect(rig.android.isEmpty)
    }

    @Test func aCommandAlreadyDownWhenTheControlAppearsIsAndroidsToItsEnd() {
        let rig = Rig()
        rig.claimed = false
        rig.press(command)
        rig.claimed = true
        rig.press(returnKey)
        rig.release(returnKey, command)
        #expect(rig.uses == 0, "Android has the Command: the Return is its chord, not the control's")
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: returnKey, pressed: true),
                Seen(usage: returnKey, pressed: false), Seen(usage: command, pressed: false),
            ])
    }

    @Test func aClaimThatEndsWhileCommandIsHeldBackLetsTheNextKeyThroughWithCommand() {
        let rig = Rig()
        rig.press(command)
        rig.claimed = false
        rig.press(returnKey)
        rig.release(returnKey, command)
        #expect(rig.uses == 0)
        #expect(rig.android.first == Seen(usage: command, pressed: true))
        #expect(rig.android.count == 4)
    }

    @Test func releasingEveryKeyLiftsWhatAndroidHasAndForgetsTheRest() {
        let rig = Rig()
        rig.claimed = false
        rig.press(command, letterA)
        rig.chord.keysReleased()
        #expect(rig.android.suffix(2).map(\.pressed) == [false, false])
        #expect(Set(rig.android.suffix(2).map(\.usage)) == [command, letterA])
        rig.claimed = true
        rig.android = []
        // Nothing of the old chord is left: a fresh Command-Return is the control's.
        rig.press(command, returnKey)
        rig.release(returnKey, command)
        #expect(rig.uses == 1)
        #expect(rig.android.isEmpty)
    }

    // MARK: Another modifier, and the two Command keys

    private let otherModifiers: [UInt32] = [0xE0, 0xE1, 0xE2, 0xE4, 0xE5, 0xE6]

    @Test(arguments: [0xE0, 0xE1, 0xE2, 0xE4, 0xE5, 0xE6] as [UInt32])
    func aModifierAlreadyDownMakesCommandReturnAndroidsChord(modifier: UInt32) {
        let rig = Rig()
        rig.press(modifier, command, returnKey)
        #expect(rig.uses == 0, "Android has the other modifier: the chord is its own")
        rig.release(returnKey, command, modifier)
        #expect(
            rig.android == [
                Seen(usage: modifier, pressed: true), Seen(usage: command, pressed: true),
                Seen(usage: returnKey, pressed: true), Seen(usage: returnKey, pressed: false),
                Seen(usage: command, pressed: false), Seen(usage: modifier, pressed: false),
            ])
    }

    @Test func aModifierThatCameUpBeforeCommandLeavesTheChordTheControls() {
        let rig = Rig()
        rig.press(shift)
        rig.release(shift)
        rig.press(command, returnKey)
        rig.release(returnKey, command)
        #expect(rig.uses == 1)
        #expect(rig.android == [Seen(usage: shift, pressed: true), Seen(usage: shift, pressed: false)])
    }

    @Test func aModifierThatGoesDownAndComesUpWhileCommandIsHeldBackLeavesNothingBehind() {
        let rig = Rig()
        rig.press(command, shift)
        rig.release(shift)
        rig.press(returnKey)
        rig.release(returnKey, command)
        #expect(rig.uses == 0, "Command went to Android with the Shift, so the Return is Android's")
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: shift, pressed: true),
                Seen(usage: shift, pressed: false), Seen(usage: returnKey, pressed: true),
                Seen(usage: returnKey, pressed: false), Seen(usage: command, pressed: false),
            ])
    }

    @Test func overlappingCommandKeysEachReachAndroidWithTheirOwnPairWhenNothingIsClaimed() {
        let rig = Rig()
        rig.claimed = false
        rig.press(command, rightCommand)
        rig.release(command, rightCommand)
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: rightCommand, pressed: true),
                Seen(usage: command, pressed: false), Seen(usage: rightCommand, pressed: false),
            ])
    }

    @Test func overlappingCommandKeysAreEachALoneTapOfTheirOwnWhileClaimed() {
        let rig = Rig()
        rig.press(command, rightCommand)
        #expect(rig.android.isEmpty)
        rig.release(command, rightCommand)
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: command, pressed: false),
                Seen(usage: rightCommand, pressed: true), Seen(usage: rightCommand, pressed: false),
            ])
        #expect(rig.uses == 0)
    }

    @Test func anotherKeyUnderBothCommandKeysSendsBothAndLiftsEachWithItsOwnUp() {
        let rig = Rig()
        rig.press(command, rightCommand, letterA)
        rig.release(letterA, rightCommand, command)
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: rightCommand, pressed: true),
                Seen(usage: letterA, pressed: true), Seen(usage: letterA, pressed: false),
                Seen(usage: rightCommand, pressed: false), Seen(usage: command, pressed: false),
            ])
    }

    @Test func bothCommandKeysAndReturnAreTheControlsAndLeaveNothingForAndroid() {
        let rig = Rig()
        rig.press(command, rightCommand, returnKey)
        #expect(rig.uses == 1)
        rig.release(command, rightCommand, returnKey)
        #expect(rig.android.isEmpty)
        #expect(rig.uses == 1)
    }

    @Test func aCommandAndroidAlreadyHasMakesTheOtherCommandAndTheReturnAndroidsToo() {
        let rig = Rig()
        rig.claimed = false
        rig.press(command)
        rig.claimed = true
        rig.press(rightCommand, returnKey)
        #expect(rig.uses == 0)
        rig.release(returnKey, rightCommand, command)
        #expect(
            rig.android == [
                Seen(usage: command, pressed: true), Seen(usage: rightCommand, pressed: true),
                Seen(usage: returnKey, pressed: true), Seen(usage: returnKey, pressed: false),
                Seen(usage: rightCommand, pressed: false), Seen(usage: command, pressed: false),
            ])
    }

    @Test func releasingEveryKeyLiftsEachCommandAndroidHas() {
        let rig = Rig()
        rig.claimed = false
        rig.press(command, rightCommand)
        rig.chord.keysReleased()
        #expect(rig.android.suffix(2).map(\.pressed) == [false, false])
        #expect(Set(rig.android.suffix(2).map(\.usage)) == [command, rightCommand])
    }

    @Test func aReleaseOfAKeyAndroidNeverSawGoesNowhere() {
        let rig = Rig()
        rig.release(letterA)
        rig.release(command)
        #expect(rig.android.isEmpty)
    }
}
