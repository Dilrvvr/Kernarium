// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

import java.nio.charset.StandardCharsets;

/**
 * The shape of the host's screen at boot: the one public entry of the library {@code kernarium-edges-shape}, which the
 * overlay manager (system_server) and the display edges helper both link. The host states the shape with the kernel
 * argument {@code androidboot.kernarium.edges=<value>}, which init turns into the property {@link #PROPERTY}; the
 * overlay manager reads it while it initialises the system user, decides with {@link #decide}, and the helper reads the
 * same value to adopt what was applied.
 *
 * <p>The value is the request body of {@link EdgesRequest} in a form the kernel command line carries (no space, no
 * equal sign):
 *
 * <pre>
 * value  = "1/" W "x" H "/" top "/" bottom "/" rt "/" rb "/" pad
 * top    = "-" | [anchor ":"] x "," y "," w "," h     (anchor c, l or r; x may be negative)
 * bottom = "-" | w "," h
 * </pre>
 *
 * <p>Every number has one to five digits, and W and H are 1 to 16384: the guest display's pixels at rotation 0. A value
 * is refused, in this order, when it is longer than {@link #MAXIMUM_BYTES} bytes ({@code size}), does not follow the
 * grammar ({@code syntax}), states a W or an H out of range, states a size that is not the display's own, or has a body
 * that {@link EdgesShape#legal} refuses on that display ({@code range}). There is no off form: no value, or an empty
 * one, tells nothing.
 *
 * <p>Nothing here touches the platform: the display comes in as numbers and the guard as a {@link Guard}.
 */
public final class EdgesBoot {
    /** The property init makes of the kernel argument. */
    public static final String PROPERTY = "ro.boot.kernarium.edges";
    /** The property that says what came of the value: {@code applied:<digest>}, {@code none} or {@code invalid:<why>}. */
    public static final String RESULT_PROPERTY = "sys.kernarium.edges.boot";
    /** A value longer than this many bytes is refused. */
    public static final int MAXIMUM_BYTES = 80;
    /** The state of a boot that was told nothing. */
    public static final String NONE = "none";
    /** The prefix of the state of a boot whose shape is in force; the digest of its canonical body follows. */
    public static final String APPLIED = "applied:";
    /** The prefix of the state of a boot whose value was not taken; the reason follows. */
    public static final String INVALID = "invalid:";
    /** The reasons: the value is too long, is not in the grammar, does not fit the display, or loops the boot. */
    public static final String SIZE = "size";
    public static final String SYNTAX = "syntax";
    public static final String RANGE = "range";
    public static final String LOOP = "loop";
    /** A step that could not be made (the display could not be read, the guard could not be written, the overlay manager refused). */
    public static final String ERROR = "error";

    private static final int MAXIMUM_PIXELS = 16384;

    private EdgesBoot() {
    }

    /**
     * Where the boot-loop guard lives: the digest of the shape that a boot applied and that has not yet reached boot
     * completion. A shape that crashes system_server is applied again by the restarted one, which finds its digest here
     * and applies nothing.
     */
    public interface Guard {
        /** The digest held, or null for none. */
        String read();

        /** Holds this digest, durably: when it returns true a crash that follows leaves it. */
        boolean write(String digest);

        /** Holds nothing. */
        void clear();
    }

    /** What a boot's value comes to. */
    public static final class Decision {
        /** The state for {@link #RESULT_PROPERTY}. */
        public final String state;
        /** The digest of the canonical body, or null when nothing is applied. */
        public final String digest;
        /** The canonical body, or null. */
        public final String canonical;
        /** The five values of the overlay {@code edges_a}, or null when nothing is applied. */
        public final String cutout;
        public final int radiusTop;
        public final int radiusBottom;
        public final int padding;

        Decision(String state) {
            this(state, null, null, null, 0, 0, 0);
        }

        Decision(String state, String digest, String canonical, String cutout, int radiusTop, int radiusBottom, int padding) {
            this.state = state;
            this.digest = digest;
            this.canonical = canonical;
            this.cutout = cutout;
            this.radiusTop = radiusTop;
            this.radiusBottom = radiusBottom;
            this.padding = padding;
        }

        /** Whether the shape is to be put in force. */
        public boolean applies() {
            return cutout != null;
        }
    }

    /** What reading a value (without a display) came to: the body and the size it states, or the reason it is refused. */
    static final class Parsed {
        final EdgesRequest.Body body;
        final int width;
        final int height;
        /** One of {@link #SIZE}, {@link #SYNTAX} and {@link #RANGE}, or null. */
        final String refused;

        Parsed(EdgesRequest.Body body, int width, int height, String refused) {
            this.body = body;
            this.width = width;
            this.height = height;
            this.refused = refused;
        }
    }

    private static Parsed refused(String why) {
        return new Parsed(null, 0, 0, why);
    }

    /**
     * Reads a value: its length, its grammar and the range of the size it states. The body is the request's, read by
     * the request's own parser, so the numbers follow the same rules (one to five digits, leading zeros read as the
     * number, {@code -0} as zero, an explicit centre anchor as none).
     */
    static Parsed parse(String value) {
        if (value.getBytes(StandardCharsets.UTF_8).length > MAXIMUM_BYTES) {
            return refused(SIZE);
        }
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c <= 0x20 || c > 0x7e || c == '=') {
                return refused(SYNTAX);
            }
        }
        String[] pieces = value.split("/", -1);
        if (pieces.length != 7 || !"1".equals(pieces[0])) {
            return refused(SYNTAX);
        }
        int x = pieces[1].indexOf('x');
        if (x < 0) {
            return refused(SYNTAX);
        }
        int width = number(pieces[1].substring(0, x));
        int height = number(pieces[1].substring(x + 1));
        if (width < 0 || height < 0) {
            return refused(SYNTAX);
        }
        EdgesRequest.Body body = EdgesRequest.parseBody(
                new String[] {"top=" + pieces[2], "bottom=" + pieces[3], "rt=" + pieces[4], "rb=" + pieces[5], "pad=" + pieces[6]}, 0);
        if (body == null) {
            return refused(SYNTAX);
        }
        if (width < 1 || width > MAXIMUM_PIXELS || height < 1 || height > MAXIMUM_PIXELS) {
            return refused(RANGE);
        }
        return new Parsed(body, width, height, null);
    }

    /** One to five digits, or -1. */
    private static int number(String text) {
        if (text.isEmpty() || text.length() > 5) {
            return -1;
        }
        int out = 0;
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            if (c < '0' || c > '9') {
                return -1;
            }
            out = out * 10 + (c - '0');
        }
        return out;
    }

    /**
     * The canonical body of a value that is well formed (its grammar and the range of its size, with no display), or null.
     * What the helper compares with the overlay manager's result.
     */
    static String canonical(String value) {
        if (value == null || value.isEmpty()) {
            return null;
        }
        Parsed parsed = parse(value);
        return parsed.refused == null ? parsed.body.canonical() : null;
    }

    /**
     * What the boot's value comes to on this display. {@code width} and {@code height} are the display's current mode in
     * physical pixels at rotation 0, {@code maxWidth} and {@code maxHeight} its largest mode, and {@code densityDpi} its
     * density. A value that is valid is applied unless the guard holds its digest, in which case a boot that did not reach
     * completion applied it already and nothing is applied; otherwise the guard takes the digest before the caller acts.
     */
    public static Decision decide(String value, int width, int height, int densityDpi, int maxWidth, int maxHeight, Guard guard) {
        if (value == null || value.isEmpty()) {
            return new Decision(NONE);
        }
        Parsed parsed = parse(value);
        if (parsed.refused != null) {
            return new Decision(INVALID + parsed.refused);
        }
        if (parsed.width != width || parsed.height != height) {
            return new Decision(INVALID + RANGE);
        }
        EdgesShape.Display display = new EdgesShape.Display(width, height, densityDpi, maxWidth, maxHeight);
        if (!EdgesShape.legal(parsed.body, display)) {
            return new Decision(INVALID + RANGE);
        }
        EdgesShape.Shape shape = EdgesShape.build(parsed.body, display);
        if (shape == null) {
            return new Decision(INVALID + RANGE);
        }
        String canonical = parsed.body.canonical();
        String digest = EdgesRequest.digest(canonical);
        if (guard != null) {
            if (digest.equals(guard.read())) {
                return new Decision(INVALID + LOOP);
            }
            if (!guard.write(digest)) {
                return new Decision(INVALID + ERROR);
            }
        }
        return new Decision(APPLIED + digest, digest, canonical, shape.cutout, shape.radiusTop, shape.radiusBottom, shape.padding);
    }

    /** The boot reached completion: what the guard held is no longer a boot that might loop. */
    public static void completed(Guard guard) {
        guard.clear();
    }
}
