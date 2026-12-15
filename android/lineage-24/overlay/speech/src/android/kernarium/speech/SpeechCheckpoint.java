// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

final class SpeechCheckpoint {
    // Leave room for the host's conversion of word markers through rate and pitch.
    private static final int MARKER_MARGIN_MILLIS = 100;

    private SpeechCheckpoint() {}

    static int resumeOffset(Iterable<SpeechWire.Range> markers, long acceptedSamples, int sampleRate) {
        long reliableThrough = acceptedSamples - (long) sampleRate * MARKER_MARGIN_MILLIS / 1000;
        int offset = 0;
        for (var marker : markers) {
            if (marker.sample() <= reliableThrough) {
                offset = Math.max(offset, Math.toIntExact(marker.start()));
            }
        }
        return offset;
    }
}
