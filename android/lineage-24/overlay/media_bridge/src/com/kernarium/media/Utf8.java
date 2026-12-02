// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.io.ByteArrayOutputStream;

/** The one way text leaves the tool: strictly valid UTF-8, cut at a code point, at most a given length. */
final class Utf8 {
    private Utf8() {}

    private static final int REPLACEMENT = 0xFFFD;

    /**
     * The UTF-8 of {@code text}, at most {@code maxBytes} long and never cut inside a character. A
     * surrogate without its partner is U+FFFD, so the bytes are always valid UTF-8 that the host's
     * strict decoder takes. Only the first characters that fit are read, whatever the length of the
     * text. {@code null} is empty.
     */
    static byte[] cut(CharSequence text, int maxBytes) {
        if (text == null || maxBytes <= 0) {
            return new byte[0];
        }
        ByteArrayOutputStream out = new ByteArrayOutputStream(Math.min(maxBytes, 256));
        int length = text.length();
        int i = 0;
        while (i < length) {
            int codePoint = text.charAt(i);
            int units = 1;
            if (Character.isHighSurrogate((char) codePoint)) {
                if (i + 1 < length && Character.isLowSurrogate(text.charAt(i + 1))) {
                    codePoint = Character.toCodePoint((char) codePoint, text.charAt(i + 1));
                    units = 2;
                } else {
                    codePoint = REPLACEMENT;
                }
            } else if (Character.isLowSurrogate((char) codePoint)) {
                codePoint = REPLACEMENT;
            }
            int size = codePoint < 0x80 ? 1 : codePoint < 0x800 ? 2 : codePoint < 0x10000 ? 3 : 4;
            if (out.size() + size > maxBytes) {
                break;
            }
            if (size == 1) {
                out.write(codePoint);
            } else if (size == 2) {
                out.write(0xC0 | (codePoint >> 6));
                out.write(0x80 | (codePoint & 0x3F));
            } else if (size == 3) {
                out.write(0xE0 | (codePoint >> 12));
                out.write(0x80 | ((codePoint >> 6) & 0x3F));
                out.write(0x80 | (codePoint & 0x3F));
            } else {
                out.write(0xF0 | (codePoint >> 18));
                out.write(0x80 | ((codePoint >> 12) & 0x3F));
                out.write(0x80 | ((codePoint >> 6) & 0x3F));
                out.write(0x80 | (codePoint & 0x3F));
            }
            i += units;
        }
        return out.toByteArray();
    }
}
