// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import java.text.BreakIterator;
import java.util.Locale;

final class SpeechChunks {
    static final long BYTE_LIMIT = 4L * 1024 * 1024;
    static final int BUFFER_SIZE = 8192;
    private static final long MAX_MARKUP_MILLIS = 285_000;
    private static final String XML = "<?xml";
    private static final String SPEAK = "<speak";

    private final CharSequence text;
    private final String content;
    private final BreakIterator sentences;
    private final int limit;
    private int offset;

    SpeechChunks(CharSequence text, Locale locale, int rate) {
        this.text = text;
        content = text.toString();
        if (isMarkup(content)) {
            limit = text.length();
            sentences = null;
        } else {
            limit = Math.max(30, 3 * Math.min(100, rate));
            sentences = BreakIterator.getSentenceInstance(locale);
            sentences.setText(content);
        }
    }

    boolean hasNext() {
        return offset < text.length();
    }

    CharSequence next() {
        if (sentences == null) {
            offset = text.length();
            return text;
        }
        int cap = Math.min(offset + limit, text.length());
        int end = cap;
        if (end < text.length()) {
            int sentence = sentences.preceding(end + 1);
            if (sentence >= offset + 30 && !startsWithMarkupPrefix(content, sentence)) {
                end = sentence;
            } else {
                int word = -1;
                for (int i = end; i >= offset + 30; --i) {
                    if (startsWithMarkupPrefix(content, i)) {
                        continue;
                    }
                    char previous = text.charAt(i - 1);
                    if (Character.isWhitespace(previous)) {
                        if (word < 0) {
                            word = i;
                        }
                    } else if (",;:،؛、，；：".indexOf(previous) >= 0) {
                        word = i;
                        break;
                    }
                }
                if (word >= 0) {
                    end = word;
                }
            }
            if (startsWithMarkupPrefix(content, end)) {
                --end; // Leave the preceding character with the markup-looking tail.
            }
            // A UTF-16 boundary has to leave a whole supplementary character on one side.
            if (Character.isHighSurrogate(text.charAt(end - 1))
                    && Character.isLowSurrogate(text.charAt(end))) {
                --end;
            }
        }
        CharSequence chunk = text.subSequence(offset, end);
        offset = end;
        return chunk;
    }

    static boolean isMarkup(CharSequence text) {
        String source = text.toString();
        if (source.startsWith(XML)) {
            int terminator = source.indexOf("?>");
            if (terminator >= 0) {
                source = source.substring(terminator + 2).trim();
            }
        }
        return source.startsWith(SPEAK);
    }

    private static boolean startsWithMarkupPrefix(String content, int start) {
        return content.startsWith(SPEAK, start) || content.startsWith(XML, start);
    }

    static int plainStart(String content, int start) {
        return start > 0 && startsWithMarkupPrefix(content, start)
                ? content.offsetByCodePoints(start, -1) : start;
    }

    static long deadlineMillis(int characters, int rate) {
        long denominator = 14L * rate;
        return Math.min(MAX_MARKUP_MILLIS, Math.max(2000, (300_000L * characters + denominator - 1) / denominator));
    }
}
