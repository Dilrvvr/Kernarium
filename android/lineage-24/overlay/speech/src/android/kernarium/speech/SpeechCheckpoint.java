// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import java.util.ArrayList;
import java.util.HashMap;

final class SpeechCheckpoint {
    // Leave room for the host's conversion of word markers through rate and pitch.
    private static final int MARKER_MARGIN_MILLIS = 100;

    private SpeechCheckpoint() {}

    static int resumeOffset(Iterable<SpeechWire.Range> markers, long acceptedSamples, int sampleRate) {
        long reliableThrough = acceptedSamples - (long) sampleRate * MARKER_MARGIN_MILLIS / 1000;
        var reached = new ArrayList<SpeechWire.Range>();
        // A voice can give several words one position (CJK phrases, grouped numbers).
        // Only the first of them in the text is known to have begun.
        var firstAt = new HashMap<Long, Long>();
        for (var marker : markers) {
            if (marker.sample() <= reliableThrough) {
                reached.add(marker);
                firstAt.merge(marker.sample(), marker.start(), Math::min);
            }
        }
        long offset = 0;
        for (long start : firstAt.values()) {
            offset = Math.max(offset, start);
        }
        // A voice can also start a word inside another; resume at the outer one's start.
        for (boolean moved = true; moved;) {
            moved = false;
            for (var marker : reached) {
                if (marker.start() < offset && offset < marker.end()) {
                    offset = marker.start();
                    moved = true;
                }
            }
        }
        return Math.toIntExact(offset);
    }
}
