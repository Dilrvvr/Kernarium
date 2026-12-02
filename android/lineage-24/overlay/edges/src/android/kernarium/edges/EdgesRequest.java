// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

/**
 * One request from the host: the line it writes into the setting, parsed, validated and put in canonical form. The
 * line is ASCII, fields joined by single spaces, in this order:
 *
 * <pre>
 * v=1 n=&lt;id&gt; g=&lt;generation&gt; m=&lt;a|c&gt; (off | top=&lt;top&gt; bottom=&lt;bottom&gt; rt=&lt;n&gt; rb=&lt;n&gt; pad=&lt;n&gt;)
 * top    = "-" | [anchor ":"] x "," y "," w "," h      (anchor c, l or r; x may be negative)
 * bottom = "-" | w "," h
 * </pre>
 *
 * <p>Nothing here touches the platform. The host's text never reaches the framework's path parser: only the
 * integers parsed here do, through {@link EdgesShape}'s one template. Every number has at most five digits, so a
 * request holds no value that can overflow an int in the checks that follow.
 */
final class EdgesRequest {
    /** The highest version of the protocol this helper speaks. */
    static final int VERSION = 1;
    /** A line longer than this is refused. */
    static final int MAXIMUM_LINE = 116;
    /** The refusal of a line that does not follow the grammar. */
    static final String REFUSED_SYNTAX = "refused:syntax";
    /** The refusal of a line of another version. */
    static final String REFUSED_VERSION = "refused:version";

    private EdgesRequest() {
    }

    /** The top piece (the island, the notch or the camera). */
    static final class Top {
        /** {@code 'c'} (x from the display's centre), {@code 'l'} (from the left edge) or {@code 'r'} (from the right). */
        final char anchor;
        final int x;
        final int y;
        final int w;
        final int h;

        Top(char anchor, int x, int y, int w, int h) {
            this.anchor = anchor;
            this.x = x;
            this.y = y;
            this.w = w;
            this.h = h;
        }
    }

    /** The band at the bottom, centred. */
    static final class Band {
        final int w;
        final int h;

        Band(int w, int h) {
            this.w = w;
            this.h = h;
        }
    }

    /** What a request asks for: a body, or off when {@link Parsed#body} is null. */
    static final class Body {
        /** Null for no top piece. */
        final Top top;
        /** Null for no band. */
        final Band band;
        final int rt;
        final int rb;
        final int pad;

        Body(Top top, Band band, int rt, int rb, int pad) {
            this.top = top;
            this.band = band;
            this.rt = rt;
            this.rb = rb;
            this.pad = pad;
        }

        /** Whether the body asks for nothing: no cutout, no radius and no padding, which is what a display shows with no overlay. */
        boolean flat() {
            return top == null && band == null && rt == 0 && rb == 0 && pad == 0;
        }

        /** The body re-serialized from its values: no leading zeros, the default anchor left out. */
        String canonical() {
            StringBuilder out = new StringBuilder(64);
            out.append("top=");
            if (top == null) {
                out.append('-');
            } else {
                if (top.anchor != 'c') {
                    out.append(top.anchor).append(':');
                }
                out.append(top.x).append(',').append(top.y).append(',').append(top.w).append(',').append(top.h);
            }
            out.append(" bottom=");
            if (band == null) {
                out.append('-');
            } else {
                out.append(band.w).append(',').append(band.h);
            }
            return out.append(" rt=").append(rt).append(" rb=").append(rb).append(" pad=").append(pad).toString();
        }
    }

    /**
     * The result of reading a line. When {@link #error} is null the line is a request: {@link #id}, {@link
     * #generation} and {@link #mode} are set and {@link #body} is its body, or null for off. Otherwise the line is
     * refused with that state, and {@link #id} and {@link #generation} are what the answer may echo (null and -1
     * where the line did not hold them in the grammar's form).
     */
    static final class Parsed {
        final String error;
        final String id;
        final int generation;
        final char mode;
        final Body body;

        Parsed(String error, String id, int generation, char mode, Body body) {
            this.error = error;
            this.id = id;
            this.generation = generation;
            this.mode = mode;
            this.body = body;
        }

        boolean isOff() {
            return error == null && body == null;
        }

        /** The canonical body, or {@code off}. */
        String canonical() {
            return body == null ? "off" : body.canonical();
        }

        /** The digest of the canonical body, which is also {@code off}'s: the first 8 hex digits of its SHA-256. */
        String digest() {
            return EdgesRequest.digest(canonical());
        }
    }

    private static Parsed refused(String error, String id, int generation) {
        return new Parsed(error, id, generation, '\0', null);
    }

    /**
     * Reads a line. The version is read first, and a version other than 1 is refused before anything else of the line
     * is: a later version may have a longer line, other fields, other characters. Then the line must be printable
     * ASCII and at most {@link #MAXIMUM_LINE} bytes. After that the fields are read in order; a line that fails the
     * grammar answers with its own id and generation when they were well formed.
     */
    static Parsed parse(String line) {
        if (line == null) {
            return refused(REFUSED_SYNTAX, null, -1);
        }
        int space = line.indexOf(' ');
        String first = space < 0 ? line : line.substring(0, space);
        if (!first.startsWith("v=") || !digits(first, 2, 5)) {
            return refused(REFUSED_SYNTAX, null, -1);
        }
        if (!"v=1".equals(first)) {
            return refused(REFUSED_VERSION, null, -1);
        }
        if (line.length() > MAXIMUM_LINE) {
            return refused(REFUSED_SYNTAX, null, -1);
        }
        for (int i = 0; i < line.length(); i++) {
            char c = line.charAt(i);
            if (c < 0x20 || c > 0x7e) {
                return refused(REFUSED_SYNTAX, null, -1);
            }
        }
        String[] fields = line.split(" ", -1);
        String id = null;
        int generation = -1;
        if (fields.length > 1 && isId(fields[1])) {
            id = fields[1].substring(2);
            if (fields.length > 2 && fields[2].startsWith("g=") && digits(fields[2], 2, 5)) {
                generation = Integer.parseInt(fields[2].substring(2));
            }
        }
        if (id == null || generation < 0 || fields.length < 5 || fields[3].length() != 3
                || !fields[3].startsWith("m=") || (fields[3].charAt(2) != 'a' && fields[3].charAt(2) != 'c')) {
            return refused(REFUSED_SYNTAX, id, id == null ? -1 : generation);
        }
        char mode = fields[3].charAt(2);
        if (fields.length == 5 && "off".equals(fields[4])) {
            return new Parsed(null, id, generation, mode, null);
        }
        Body body = fields.length == 9 ? parseBody(fields, 4) : null;
        return body == null ? refused(REFUSED_SYNTAX, id, generation) : new Parsed(null, id, generation, mode, body);
    }

    /** The body of five fields from {@code at}, or null when it does not follow the grammar. */
    static Body parseBody(String[] fields, int at) {
        String top = value(fields[at], "top=");
        String bottom = value(fields[at + 1], "bottom=");
        String rt = value(fields[at + 2], "rt=");
        String rb = value(fields[at + 3], "rb=");
        String pad = value(fields[at + 4], "pad=");
        if (top == null || bottom == null || rt == null || rb == null || pad == null) {
            return null;
        }
        Top piece = null;
        if (!"-".equals(top)) {
            char anchor = 'c';
            String numbers = top;
            if (top.length() > 1 && top.charAt(1) == ':') {
                anchor = top.charAt(0);
                if (anchor != 'c' && anchor != 'l' && anchor != 'r') {
                    return null;
                }
                numbers = top.substring(2);
            }
            String[] parts = numbers.split(",", -1);
            if (parts.length != 4) {
                return null;
            }
            int x = signed(parts[0]);
            int y = unsigned(parts[1]);
            int w = unsigned(parts[2]);
            int h = unsigned(parts[3]);
            if (x == INVALID || y == INVALID || w == INVALID || h == INVALID) {
                return null;
            }
            piece = new Top(anchor, x, y, w, h);
        }
        Band band = null;
        if (!"-".equals(bottom)) {
            String[] parts = bottom.split(",", -1);
            if (parts.length != 2) {
                return null;
            }
            int w = unsigned(parts[0]);
            int h = unsigned(parts[1]);
            if (w == INVALID || h == INVALID) {
                return null;
            }
            band = new Band(w, h);
        }
        int rtValue = unsigned(rt);
        int rbValue = unsigned(rb);
        int padValue = unsigned(pad);
        if (rtValue == INVALID || rbValue == INVALID || padValue == INVALID) {
            return null;
        }
        return new Body(piece, band, rtValue, rbValue, padValue);
    }

    private static final int INVALID = Integer.MIN_VALUE;

    private static String value(String field, String name) {
        return field.startsWith(name) ? field.substring(name.length()) : null;
    }

    /** {@code n=} and eight lower case hex digits. */
    private static boolean isId(String field) {
        if (field.length() != 10 || !field.startsWith("n=")) {
            return false;
        }
        for (int i = 2; i < 10; i++) {
            char c = field.charAt(i);
            if ((c < '0' || c > '9') && (c < 'a' || c > 'f')) {
                return false;
            }
        }
        return true;
    }

    /** Whether the text from {@code from} to its end is one to {@code most} ASCII digits. */
    private static boolean digits(String text, int from, int most) {
        int count = text.length() - from;
        if (count < 1 || count > most) {
            return false;
        }
        for (int i = from; i < text.length(); i++) {
            char c = text.charAt(i);
            if (c < '0' || c > '9') {
                return false;
            }
        }
        return true;
    }

    private static int unsigned(String text) {
        return digits(text, 0, 5) ? Integer.parseInt(text) : INVALID;
    }

    private static int signed(String text) {
        if (text.startsWith("-")) {
            return digits(text, 1, 5) ? -Integer.parseInt(text.substring(1)) : INVALID;
        }
        return unsigned(text);
    }

    /** The first 8 lower case hex digits of the SHA-256 of the text's ASCII bytes. */
    static String digest(String canonical) {
        return sha256(canonical).substring(0, 8);
    }

    /** The 64 lower case hex digits of the SHA-256 of the text's ASCII bytes: what tells one canonical body from another. */
    static String sha256(String canonical) {
        try {
            byte[] hash = MessageDigest.getInstance("SHA-256").digest(canonical.getBytes(StandardCharsets.US_ASCII));
            StringBuilder out = new StringBuilder(64);
            for (byte b : hash) {
                out.append(Character.forDigit((b >> 4) & 0xf, 16)).append(Character.forDigit(b & 0xf, 16));
            }
            return out.toString();
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    /** The answer line: {@code v=1 n=<id|boot|-> g=<generation|-> d=<digest|off|-> s=<state>}. */
    static String answer(String id, int generation, String digest, String state) {
        return "v=1 n=" + (id == null ? "-" : id) + " g=" + (generation < 0 ? "-" : Integer.toString(generation))
                + " d=" + (digest == null ? "-" : digest) + " s=" + state;
    }
}
