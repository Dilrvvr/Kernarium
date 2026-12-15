// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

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
        System.out.println("PASS speech checkpoints use accepted samples and the 100 ms margin");
    }

    private static void check(List<SpeechWire.Range> markers, long samples, int expected) {
        int actual = SpeechCheckpoint.resumeOffset(markers, samples, RATE);
        if (actual != expected) {
            throw new AssertionError("resume offset " + actual + " expected " + expected
                    + " after " + samples + " accepted samples");
        }
    }
}
