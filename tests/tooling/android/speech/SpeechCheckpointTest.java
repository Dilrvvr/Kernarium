// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

final class SpeechCheckpointTest {
    private static final int RATE = 22050;

    public static void main(String[] ignored) {
        var first = new SpeechWire.Range(4, 8, 4410);
        var next = new SpeechWire.Range(9, 17, 8820);
        var markers = List.of(first, next);
        check(markers, 4409, 0);
        check(markers, 6614, 0);
        check(markers, 6615, 4);
        check(markers, 11024, 4);
        check(markers, 11025, 9);
        check(List.of(next, first), 11025, 9);
        check(List.of(), 22050, 0);
        sharedPositions();
        System.out.println("PASS speech checkpoints use accepted samples and the 100 ms margin");
    }

    // System voices can give one sample position to several words (Japanese and
    // Thai phrases, grouped numbers) and can start a word inside another one.
    // The host cannot tell which of them is being spoken, so none may be skipped.
    private static void sharedPositions() {
        var group = List.of(new SpeechWire.Range(0, 2, 1000), new SpeechWire.Range(2, 3, 20000),
                new SpeechWire.Range(3, 6, 20000), new SpeechWire.Range(6, 7, 20000),
                new SpeechWire.Range(7, 9, 60000));
        check(group, 22204, 0);
        check(group, 22205, 2);
        check(group, 62204, 2);
        check(group, 62205, 7);
        var reversed = new ArrayList<>(group);
        Collections.reverse(reversed);
        check(reversed, 22205, 2);

        var inside = List.of(new SpeechWire.Range(4, 7, 1000), new SpeechWire.Range(10, 13, 5000),
                new SpeechWire.Range(11, 14, 9000), new SpeechWire.Range(14, 18, 30000));
        check(inside, 11204, 10);
        check(inside, 11205, 10);
        check(inside, 32205, 14);

        var chain = List.of(new SpeechWire.Range(0, 4, 1000), new SpeechWire.Range(2, 6, 3000),
                new SpeechWire.Range(5, 8, 5000));
        check(chain, 7205, 0);
        // Words that only touch stay separate.
        check(List.of(new SpeechWire.Range(0, 4, 1000), new SpeechWire.Range(4, 8, 5000)), 7205, 4);

        // A voice can place a word before one that precedes it in the text.
        var inverted = List.of(new SpeechWire.Range(0, 3, 0), new SpeechWire.Range(4, 7, 8820),
                new SpeechWire.Range(8, 13, 4410));
        check(inverted, 6615, 4);
        check(inverted, 11025, 4);

        // The start of the audio is a position like any other.
        var atStart = List.of(new SpeechWire.Range(0, 3, 0), new SpeechWire.Range(4, 7, 0));
        check(atStart, 2205, 0);
        // Every word of a shared position counts as one to resume outside of.
        check(List.of(atStart.get(0), atStart.get(1), new SpeechWire.Range(5, 13, 4410)), 6615, 4);
    }

    private static void check(List<SpeechWire.Range> markers, long samples, int expected) {
        int actual = SpeechCheckpoint.resumeOffset(markers, samples, RATE);
        if (actual != expected) {
            throw new AssertionError("resume offset " + actual + " expected " + expected
                    + " after " + samples + " accepted samples");
        }
    }
}
