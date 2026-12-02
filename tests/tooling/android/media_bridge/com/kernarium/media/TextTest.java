// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.nio.ByteBuffer;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.Random;

/** Utf8.cut, Position and the package-name rule. */
public final class TextTest {
    private TextTest() {}

    public static void main(String[] args) throws Exception {
        // Whatever the units, the result is valid UTF-8, within the bound, and the longest prefix that fits.
        Random random = new Random(7);
        for (int i = 0; i < 3000; i++) {
            StringBuilder text = new StringBuilder();
            int units = random.nextInt(60);
            for (int u = 0; u < units; u++) {
                int kind = random.nextInt(6);
                text.append(kind == 0 ? (char) (0xD800 + random.nextInt(0x800))
                        : kind == 1 ? (char) random.nextInt(0x80)
                        : kind == 2 ? (char) (0x80 + random.nextInt(0x780))
                        : kind == 3 ? (char) (0x800 + random.nextInt(0xD000))
                        : kind == 4 ? (char) (0xE000 + random.nextInt(0x2000))
                        : 'x');
                if (kind == 0 && random.nextBoolean()) {
                    text.append((char) (0xDC00 + random.nextInt(0x400)));
                }
            }
            int max = random.nextInt(80);
            byte[] cut = Utf8.cut(text, max);
            Check.isTrue(cut.length <= max, "within the bound");
            String decoded = StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(cut)).toString();
            // A reference: replace unpaired surrogates, encode, and find the longest prefix of whole characters.
            StringBuilder clean = new StringBuilder();
            for (int c = 0; c < text.length(); c++) {
                char unit = text.charAt(c);
                if (Character.isHighSurrogate(unit) && c + 1 < text.length() && Character.isLowSurrogate(text.charAt(c + 1))) {
                    clean.append(unit).append(text.charAt(++c));
                } else if (Character.isSurrogate(unit)) {
                    clean.append('�');
                } else {
                    clean.append(unit);
                }
            }
            String expected = "";
            for (int end = 0; end <= clean.length(); end++) {
                if (end > 0 && Character.isHighSurrogate(clean.charAt(end - 1)) && end < clean.length()) {
                    continue;
                }
                String prefix = clean.substring(0, end);
                if (prefix.getBytes(StandardCharsets.UTF_8).length <= max) {
                    expected = prefix;
                }
            }
            Check.equal(expected, decoded, "the longest whole prefix that fits");
        }
        Check.equal(0, Utf8.cut(null, 10).length, "null is empty");
        Check.equal(0, Utf8.cut("abc", 0).length, "a zero bound is empty");
        Check.equal(0, Utf8.cut("abc", -1).length, "a negative bound is empty");
        StringBuilder huge = new StringBuilder();
        for (int i = 0; i < 5_000_000; i++) {
            huge.append('€');
        }
        Check.equal(1023, Utf8.cut(huge, 1024).length, "a huge text is cut after a bounded read");

        // Position: carried at the speed while the state advances, bounded in both ends.
        Check.equal(-1L, Position.now(-1, 100, 200, 1f, true, 1000), "no position stays none");
        Check.equal(1000L, Position.now(1000, 100, 200, 1f, false, -1), "a standing state does not carry");
        Check.equal(1100L, Position.now(1000, 100, 200, 1f, true, -1), "a playing state carries the time");
        Check.equal(1200L, Position.now(1000, 100, 200, 2f, true, -1), "at its speed");
        Check.equal(900L, Position.now(1000, 100, 200, -1f, true, -1), "a rewind goes back");
        Check.equal(0L, Position.now(50, 100, 200, -1f, true, -1), "never below 0");
        Check.equal(1050L, Position.now(1000, 100, 200, 1f, true, 1050), "never past the duration");
        Check.equal(1000L, Position.now(1000, 0, 200, 1f, true, -1), "an update time of 0 carries nothing");
        Check.equal(1000L, Position.now(1000, 300, 200, 1f, true, -1), "an update time in the future carries nothing");
        Check.equal(1000L + 86_400_000L, Position.now(1000, 1, Long.MAX_VALUE, 1f, true, -1),
                "the carry is at most a day");
        Check.equal(1000L, Position.now(1000, 100, 200, Float.NaN, true, -1), "NaN speed carries nothing");
        Check.equal(1000L + 100 * 16, Position.now(1000, 100, 200, 1e30f, true, -1), "a huge speed is the largest speed");
        Check.equal(1_000_000_000_000L, Position.now(Long.MAX_VALUE, 1, 2, 1f, true, -1), "a huge position is 10^12 ms");

        // The package rule is the host's.
        for (String good : new String[] {"a", "A", "_", "a.b", "a1", "org.lineageos.twelve", "a.b_c.d9", "_1"}) {
            Check.isTrue(Protocol.isPackageName(good), good + " is a package name");
        }
        for (String bad : new String[] {"", ".", "a.", ".a", "a..b", "1a", "a.1b", "a-b", "a b", "a/b", "é", null}) {
            Check.isTrue(!Protocol.isPackageName(bad), bad + " is no package name");
        }
        StringBuilder longest = new StringBuilder("a");
        while (longest.length() < 255) {
            longest.append('b');
        }
        Check.isTrue(Protocol.isPackageName(longest.toString()), "255 characters are a package name");
        Check.isTrue(!Protocol.isPackageName(longest + "b"), "256 are not");
        Check.pass("TextTest");
    }
}
