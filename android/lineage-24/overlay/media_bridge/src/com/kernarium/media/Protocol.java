// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

/**
 * The vocabulary of the media bridge's wire and every bound that it states, in one place. The
 * golden frames ({@code tests/unit/andarium/fixtures/media-bridge-golden-frames.txt}) say the same
 * in their header, and the host's decoder bounds every field again: nothing here is trusted by the
 * host, and nothing from the host is trusted here.
 *
 * <p>A frame is an 8-byte header (the magic {@code K} {@code M}, a type, a reserved byte that is
 * zero, and the payload length as an unsigned 32-bit little endian number) and the payload.
 * Integers are little endian; a string is a 16-bit byte length and UTF-8.
 */
final class Protocol {
    private Protocol() {}

    /** The version of this protocol; HELLO names the one that the host asked for. */
    static final int VERSION = 1;

    static final int MAGIC_0 = 'K';
    static final int MAGIC_1 = 'M';
    static final int HEADER_BYTES = 8;

    // Frame types. The top bit marks host to guest.
    static final int HELLO = 0x01;
    static final int NOW = 0x02;
    static final int ARTWORK = 0x03;
    static final int RESULT = 0x04;
    static final int COMMAND = 0x81;

    // Command operations.
    static final int OP_PLAY = 1;
    static final int OP_PAUSE = 2;
    static final int OP_TOGGLE = 3;
    static final int OP_NEXT = 4;
    static final int OP_PREVIOUS = 5;
    static final int OP_SEEK = 6;
    /** Android's fast forward: {@code TransportControls.fastForward}. */
    static final int OP_SKIP_FORWARD = 7;
    /** Android's rewind: {@code TransportControls.rewind}. */
    static final int OP_SKIP_BACKWARD = 8;
    static final int OP_STOP = 9;

    // What a RESULT says. "Sent" is the platform call returning, not the application having acted.
    static final int STATUS_SENT = 0;
    static final int STATUS_NO_SUCH_SESSION = 1;
    static final int STATUS_NOT_SUPPORTED = 2;
    static final int STATUS_FAILED = 3;

    // The bounds. Each is stated once, here and in the golden header.

    /** The most payload bytes of every frame but ARTWORK, in both directions. */
    static final int MAX_PAYLOAD = 16 * 1024;
    /** The longest side of an artwork picture, in pixels. */
    static final int MAX_ARTWORK_SIDE = 512;
    /** An ARTWORK payload: id, width and height, then the pixels. */
    static final int MAX_ARTWORK_PAYLOAD = 8 + MAX_ARTWORK_SIDE * MAX_ARTWORK_SIDE * 4;
    /** The most pixels of a source picture the tool reads (4,194,304); a larger one is no artwork. */
    static final long MAX_SOURCE_PIXELS = 2048L * 2048L;
    /** The longest side of a source picture the tool reads, so that one row stays small. */
    static final int MAX_SOURCE_SIDE = 4096;
    /** The most UTF-8 bytes of a title, artist or album. The tool cuts at a code point. */
    static final int MAX_STRING_BYTES = 1024;
    /** The most bytes of a package name, in either direction (Android's own limit). */
    static final int MAX_PACKAGE_BYTES = 255;
    /** The largest position or duration, in milliseconds (about 31 years). */
    static final long MAX_MS = 1_000_000_000_000L;
    /** The largest speed in either direction; the tool sends a finite number within it. */
    static final float MAX_SPEED = 16f;
    /** The fewest milliseconds between two reads of the platform and between two NOW frames. */
    static final long MIN_INTERVAL_MS = 250;
    /** The fewest milliseconds between two ARTWORK frames. */
    static final long ARTWORK_INTERVAL_MS = 1000;
    /** The most ARTWORK payload bytes in any 60 seconds. */
    static final long ARTWORK_BYTES_PER_MINUTE = 4L * 1024 * 1024;
    /** The most commands the tool carries out in any second; the rest get STATUS_FAILED. */
    static final int COMMANDS_PER_SECOND = 8;
    /** A position further than this from where the last NOW said it would be is a seek. */
    static final long SEEK_TOLERANCE_MS = 2000;
    /** The most milliseconds that a position is carried forward from the session's own update time. */
    static final long MAX_CARRY_MS = 24L * 3600 * 1000;

    /** Android's highest PlaybackState code (SKIPPING_TO_QUEUE_ITEM). */
    static final int MAX_STATE = 11;

    /**
     * Whether {@code text} is a package name: dot-separated segments of ASCII letters, digits and
     * underscores, each starting with a letter or an underscore, at most {@link #MAX_PACKAGE_BYTES}
     * in all. The host's own check is the same rule.
     */
    static boolean isPackageName(String text) {
        if (text == null || text.isEmpty() || text.length() > MAX_PACKAGE_BYTES) {
            return false;
        }
        boolean segmentStart = true;
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            if (c == '.') {
                if (segmentStart) {
                    return false;
                }
                segmentStart = true;
            } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                segmentStart = false;
            } else if (c >= '0' && c <= '9') {
                if (segmentStart) {
                    return false;
                }
            } else {
                return false;
            }
        }
        return !segmentStart;
    }
}
