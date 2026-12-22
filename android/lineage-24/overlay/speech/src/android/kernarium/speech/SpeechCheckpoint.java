// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

final class SpeechCheckpoint {
    // Leave room for the host's conversion of word markers through rate and pitch.
    private static final int MARKER_MARGIN_MILLIS = 100;

    private SpeechCheckpoint() {}

    static int resumeOffset(Iterable<SpeechWire.Range> markers, long acceptedSamples, int sampleRate) {
        long reliableThrough = acceptedSamples - (long) sampleRate * MARKER_MARGIN_MILLIS / 1000;
        long reached = -1;
        for (var marker : markers) {
            if (marker.sample() <= reliableThrough) {
                reached = Math.max(reached, marker.sample());
            }
        }
        if (reached < 0) {
            return 0;
        }
        // A voice can give several words one position (CJK phrases, grouped numbers)
        // and can place a word before one that precedes it in the text. None of the
        // words at the latest reliable position or after it is known to have ended.
        long offset = Long.MAX_VALUE;
        for (var marker : markers) {
            if (marker.sample() >= reached) {
                offset = Math.min(offset, marker.start());
            }
        }
        // A voice can also start a word inside another; resume at the outer one's start.
        for (boolean moved = true; moved;) {
            moved = false;
            for (var marker : markers) {
                if (marker.start() < offset && offset < marker.end()) {
                    offset = marker.start();
                    moved = true;
                }
            }
        }
        return Math.toIntExact(offset);
    }
}
