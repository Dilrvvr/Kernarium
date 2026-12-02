// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

/**
 * Compares what the display shows with what the request requires, for the display's actual mode and rotation.
 *
 * <p>The comparison is containment, never size: an edge's bounds must hold the required bounds on every side and may
 * reach at most {@link #TOLERANCE} pixels beyond them, so that a bound shifted sideways by one pixel, edges swapped
 * or a padding that changed alone fails even when the sizes match. A safe inset or a radius passes at the required
 * value or up to {@link #TOLERANCE} pixels more, never less. The builder puts every required edge on a whole pixel,
 * so the framework's rounding of the path's bounds is exact and a shortfall is never rounding.
 */
final class EdgesVerifier {
    /** The pixels a display may show beyond what is required. */
    static final int TOLERANCE = 2;
    /** Edge and corner order: left, top, right, bottom; top left, top right, bottom right, bottom left. */
    static final int LEFT = 0;
    static final int TOP = 1;
    static final int RIGHT = 2;
    static final int BOTTOM = 3;

    private EdgesVerifier() {
    }

    /** What a display shows, in its own rotation: the same facts the framework gives an application. */
    static final class Observed {
        /** The display's size in this rotation. */
        int width;
        int height;
        /** The rotation, {@code Surface.ROTATION_0} to {@code ROTATION_270} as 0 to 3. */
        int rotation;
        /** Each edge's bounding rectangle {left, top, right, bottom}; null or all zeros when the edge has none. */
        final int[][] bounds = new int[4][];
        /** The cutout's safe insets {left, top, right, bottom}. */
        int[] insets = new int[4];
        /** Each corner's radius (0 when there is none), by corner order, and its centre {x, y}. */
        final int[] radius = new int[4];
        final int[][] center = new int[4][];
        /** The corner padding of the status bar's content in pixels. */
        int padding;
        /** The display's density, and its largest mode in physical pixels (rotation 0): what the shape depends on. */
        int densityDpi;
        int maxWidth;
        int maxHeight;
        /**
         * The display changed while this reading was made: the geometry and the padding are not one display state, so it
         * says nothing about the shape and is read again.
         */
        boolean changed;

        /** Whether the other reading shows the same display: all of the geometry, and the density and the modes; not the padding. */
        boolean sameDisplay(Observed other) {
            if (width != other.width || height != other.height || rotation != other.rotation || densityDpi != other.densityDpi
                    || maxWidth != other.maxWidth || maxHeight != other.maxHeight
                    || !java.util.Arrays.equals(insets, other.insets) || !java.util.Arrays.equals(radius, other.radius)) {
                return false;
            }
            return java.util.Arrays.deepEquals(bounds, other.bounds) && java.util.Arrays.deepEquals(center, other.center);
        }

        /** The display's current mode at rotation 0, as the builder takes it. */
        EdgesShape.Display mode() {
            boolean flipped = (rotation & 1) != 0;
            int w = flipped ? height : width;
            int h = flipped ? width : height;
            return new EdgesShape.Display(w, h, densityDpi, maxWidth > 0 ? maxWidth : w, maxHeight > 0 ? maxHeight : h);
        }
    }

    /**
     * What a verification concludes, in three classes. The display shows the body ({@link #SHOWN}); it does not, and
     * it stayed the mode the body was built for long enough to say so ({@link #FAILED}: the body's own failure, which
     * is quarantined); or the display's mode, size or density changed underneath it in a way that leaves no verdict
     * on the body ({@link #INCONCLUSIVE}: not the body's fault, never quarantined, refused as out of range).
     */
    static final class Result {
        static final int SHOWN = 0;
        static final int FAILED = 1;
        static final int INCONCLUSIVE = 2;
        static final Result OK = new Result(SHOWN, null);

        final int kind;
        /** What differed, or why there is no verdict; null when the display shows the body. */
        final String text;

        private Result(int kind, String text) {
            this.kind = kind;
            this.text = text;
        }

        static Result failed(String text) {
            return new Result(FAILED, text);
        }

        static Result inconclusive(String text) {
            return new Result(INCONCLUSIVE, text);
        }

        boolean shown() {
            return kind == SHOWN;
        }

        boolean failed() {
            return kind == FAILED;
        }

        boolean inconclusive() {
            return kind == INCONCLUSIVE;
        }
    }

    /**
     * A body to verify, judged in the display the readings come from. {@link #initialDisplay} is the display the
     * overlay was built for and never changes; the shape that stands for the display now is built again from the body
     * whenever the display's mode, density or largest mode differs from the one the shape was built for, and a body
     * that does not fit the display now is not a failure of the body.
     */
    static final class Target {
        final EdgesRequest.Body body;
        final EdgesShape.Display initialDisplay;
        private EdgesShape.Shape shape;
        private EdgesShape.Display builtFor;

        Target(EdgesRequest.Body body, EdgesShape.Shape shape, EdgesShape.Display builtFor) {
            this.body = body;
            this.initialDisplay = builtFor;
            this.shape = shape;
            this.builtFor = builtFor;
        }

        /** The shape for the display, built again when it is not the one the shape was built for; null when the body does not fit it. */
        EdgesShape.Shape shapeFor(EdgesShape.Display display) {
            if (shape == null || !display.sameAs(builtFor)) {
                if (!EdgesShape.legal(body, display)) {
                    return null;
                }
                EdgesShape.Shape built = EdgesShape.build(body, display);
                if (built == null) {
                    return null;
                }
                shape = built;
                builtFor = display;
            }
            return shape;
        }

        /** The shape as last built, which the overlay carries. */
        EdgesShape.Shape shape() {
            return shape;
        }
    }

    /**
     * The verdict on a body from the readings of a display, poll by poll, and the rule for the end of the time. A poll
     * reads the display once; a reading that says the body does not fit the display's mode is read once more at once,
     * because the display's size and its rotation are two reads of a display that may be turning, and a pair taken
     * between them is no mode the display has.
     *
     * <ul>
     * <li>A reading that shows the body, in any mode the body fits, is {@link Result#SHOWN} at once.
     * <li>Two readings that agree that the body does not fit the mode are {@link Result#INCONCLUSIVE} at once.
     * <li>At the end of the time the verdict is {@link Result#FAILED} only when the last poll that read a mode the body
     * fits read the display's initial mode, and the display either never changed mode during the verification or has
     * been back in the initial mode for at least {@link #SETTLE_AFTER_RETURN_MILLIS}; every other end is
     * {@link Result#INCONCLUSIVE}.
     * </ul>
     */
    static final class Tracker {
        /** More than twice the time the helper's own resources take to follow an overlay of the framework. */
        static final long SETTLE_AFTER_RETURN_MILLIS = 2000;

        private static final int NOTHING = 0;
        private static final int MISMATCH_ON_INITIAL = 1;
        private static final int MISMATCH_ON_OTHER = 2;
        /** The display changed while it was read: its mode, or a reading that spans two of its states. */
        private static final int CHANGING = 3;

        private final Target target;
        private int last = NOTHING;
        private String lastText = "the display was not read";
        private boolean sawModeChange;
        private long stableSince = -1;

        Tracker(Target target) {
            this.target = target;
        }

        /** One poll at {@code now}: the verdict when it is final, null to keep polling. */
        Result step(java.util.function.Supplier<Observed> readings, long now) {
            return step(readings, now, () -> true);
        }

        /**
         * One poll at {@code now}, whose second reading (of a display whose mode the body does not fit, or of one that changed
         * while it was read) is made only while {@code more} says there is time for it; with none the poll ends there with no
         * verdict on the body.
         */
        Result step(java.util.function.Supplier<Observed> readings, long now, java.util.function.BooleanSupplier more) {
            Observed first = readings.get();
            if (first.changed) {
                // A reading of two states of the display is no state of it: whatever it shows proves nothing.
                if (!more.getAsBoolean() || (first = readings.get()).changed) {
                    last = CHANGING;
                    lastText = "the display changed while it was read";
                    return null;
                }
            }
            EdgesShape.Display mode = first.mode();
            if (target.shapeFor(mode) != null) {
                return judge(first, now);
            }
            if (!more.getAsBoolean()) {
                return Result.inconclusive("the body does not fit the display's mode " + mode.width + "x" + mode.height
                        + " and the time was out before it could be read again");
            }
            Observed second = readings.get();
            if (second.changed) {
                last = CHANGING;
                lastText = "the display changed while it was read";
                return null;
            }
            EdgesShape.Display again = second.mode();
            if (target.shapeFor(again) != null) {
                return judge(second, now);
            }
            if (mode.sameAs(again)) {
                return Result.inconclusive("the body does not fit the display's mode " + mode.width + "x" + mode.height);
            }
            last = CHANGING;
            lastText = "the display changed its mode while it was read: " + mode.width + "x" + mode.height + ", then "
                    + again.width + "x" + again.height;
            sawModeChange = true;
            stableSince = -1;
            return null;
        }

        /** A reading of a mode the body fits. */
        private Result judge(Observed seen, long now) {
            EdgesShape.Display mode = seen.mode();
            String mismatch = mismatch(target.shapeFor(mode), seen);
            if (mismatch == null) {
                return Result.OK;
            }
            lastText = mismatch;
            if (mode.sameAs(target.initialDisplay)) {
                last = MISMATCH_ON_INITIAL;
                if (stableSince < 0) {
                    stableSince = now;
                }
            } else {
                last = MISMATCH_ON_OTHER;
                sawModeChange = true;
                stableSince = -1;
            }
            return null;
        }

        /** The verdict when the time is out. */
        Result onTimeout(long now) {
            if (last == MISMATCH_ON_INITIAL && (!sawModeChange || now - stableSince >= SETTLE_AFTER_RETURN_MILLIS)) {
                return Result.failed(lastText);
            }
            return Result.inconclusive(last == MISMATCH_ON_INITIAL ? "the display changed its mode and came back: " + lastText
                    : lastText);
        }
    }

    /** How often a poll reads the display when nothing wakes it: the helper's own resources lag a display event. */
    static final long POLL_MILLIS = 100;

    /** What a poll waits with between two reads. */
    interface Waiter {
        /** Waits up to {@code millis}, less when the display changed; false when the wait was interrupted. */
        boolean pause(long millis);
    }

    /**
     * Waits up to {@code timeoutMillis} from now for a display to show a target: {@link #pollUntil} with the time that far on.
     */
    static Result poll(Target target, java.util.function.Supplier<Observed> display, java.util.function.LongSupplier clock,
            Waiter waiter, long timeoutMillis, boolean strict) {
        return pollUntil(target, display, clock, waiter, clock.getAsLong() + timeoutMillis, strict);
    }

    /**
     * Waits until {@code deadline} (on the clock's time) for a display to show a target, and returns the {@link Tracker}'s verdict. The
     * loop of {@link EdgesPorts.Verification#await}, with its clock, its read and its wait handed in so that a test runs it on a clock
     * that reads and waits move.
     *
     * <p>The time is kept across the reads. No read starts once the time is out (at the time itself for a verification, before it for a
     * strict poll), the first included: a deadline that was spent before the poll began leaves nothing to read, and a second read of a
     * torn reading is made only while there is time. So a poll ends at most one read after its time, whatever the reads cost. A
     * {@code strict} poll is a check's or the boot's, which someone waits for: a matching read that ends after the time is no answer (it
     * is inconclusive, never the shape). A verification, which no one waits for at that moment, takes the shape it reads.
     */
    static Result pollUntil(Target target, java.util.function.Supplier<Observed> display, java.util.function.LongSupplier clock,
            Waiter waiter, long deadline, boolean strict) {
        final Tracker tracker = new Tracker(target);
        while (true) {
            long now = clock.getAsLong();
            if (strict ? now >= deadline : now > deadline) {
                return tracker.onTimeout(now);
            }
            Result result = tracker.step(display, now, () -> {
                long at = clock.getAsLong();
                return strict ? at < deadline : at <= deadline;
            });
            long after = clock.getAsLong();
            if (result != null) {
                if (strict && result.shown() && after > deadline) {
                    return Result.inconclusive("the display was read after the time of the read, at +" + (after - deadline) + " ms");
                }
                return result;
            }
            if (after >= deadline) {
                return tracker.onTimeout(after);
            }
            if (!waiter.pause(Math.min(deadline - after, POLL_MILLIS))) {
                return tracker.onTimeout(clock.getAsLong());
            }
        }
    }

    /** The display's rectangle after turning the display by {@code rotation} quarter turns, as the framework turns it. */
    static int[] rotateRect(int[] r, int width, int height, int rotation) {
        switch (rotation) {
            case 1:
                return new int[] {r[1], width - r[2], r[3], width - r[0]};
            case 2:
                return new int[] {width - r[2], height - r[3], width - r[0], height - r[1]};
            case 3:
                return new int[] {height - r[3], r[0], height - r[1], r[2]};
            default:
                return r.clone();
        }
    }

    /** The edge a piece on {@code edge} at rotation 0 is on after {@code rotation} quarter turns. */
    static int rotatedEdge(int edge, int rotation) {
        return (edge - rotation + 4) % 4;
    }

    /** What a display must show for a shape: exact values, with no excess. */
    static Observed expected(EdgesShape.Shape shape, int rotation) {
        Observed out = new Observed();
        out.rotation = rotation;
        boolean flipped = (rotation & 1) != 0;
        out.width = flipped ? shape.height : shape.width;
        out.height = flipped ? shape.width : shape.height;
        if (shape.top != null) {
            out.bounds[rotatedEdge(TOP, rotation)] = rotateRect(shape.top, shape.width, shape.height, rotation);
            out.insets[rotatedEdge(TOP, rotation)] = shape.top[3];
        }
        if (shape.bottom != null) {
            out.bounds[rotatedEdge(BOTTOM, rotation)] = rotateRect(shape.bottom, shape.width, shape.height, rotation);
            out.insets[rotatedEdge(BOTTOM, rotation)] = shape.height - shape.bottom[1];
        }
        int[] radii = {shape.bodyRadiusTop, shape.bodyRadiusTop, shape.bodyRadiusBottom, shape.bodyRadiusBottom};
        for (int corner = 0; corner < 4; corner++) {
            int turned = (corner - rotation + 4) % 4;
            out.radius[turned] = radii[corner];
        }
        for (int corner = 0; corner < 4; corner++) {
            out.center[corner] = cornerCenter(corner, out.radius[corner], out.width, out.height);
        }
        out.padding = shape.bodyPadding;
        return out;
    }

    /** A corner's centre for a radius in a display of the size; {0, 0} where there is no corner. */
    static int[] cornerCenter(int corner, int radius, int width, int height) {
        if (radius <= 0) {
            return new int[] {0, 0};
        }
        switch (corner) {
            case 0:
                return new int[] {radius, radius};
            case 1:
                return new int[] {width - radius, radius};
            case 2:
                return new int[] {width - radius, height - radius};
            default:
                return new int[] {radius, height - radius};
        }
    }

    private static boolean empty(int[] r) {
        return r == null || r[2] <= r[0] || r[3] <= r[1];
    }

    /**
     * What differs between the display and the shape, or null when the display shows the shape: the first
     * difference, named, so that the answer's log line says which.
     */
    static String mismatch(EdgesShape.Shape shape, Observed actual) {
        Observed want = expected(shape, actual.rotation);
        if (actual.width != want.width || actual.height != want.height) {
            return "display " + actual.width + "x" + actual.height + " is not " + want.width + "x" + want.height;
        }
        String[] edges = {"left", "top", "right", "bottom"};
        for (int edge = 0; edge < 4; edge++) {
            int[] need = want.bounds[edge];
            int[] have = actual.bounds[edge];
            if (need == null) {
                if (!empty(have)) {
                    return edges[edge] + " bounds " + show(have) + " where none is required";
                }
            } else if (empty(have)) {
                return edges[edge] + " bounds are empty, required " + show(need);
            } else if (have[0] > need[0] || have[1] > need[1] || have[2] < need[2] || have[3] < need[3]) {
                return edges[edge] + " bounds " + show(have) + " do not contain " + show(need);
            } else if (need[0] - have[0] > TOLERANCE || need[1] - have[1] > TOLERANCE
                    || have[2] - need[2] > TOLERANCE || have[3] - need[3] > TOLERANCE) {
                return edges[edge] + " bounds " + show(have) + " reach beyond " + show(need);
            }
            int inset = actual.insets == null ? 0 : actual.insets[edge];
            if (inset < want.insets[edge] || inset > want.insets[edge] + TOLERANCE) {
                return edges[edge] + " inset " + inset + " is not " + want.insets[edge];
            }
        }
        for (int corner = 0; corner < 4; corner++) {
            int need = want.radius[corner];
            int have = actual.radius[corner];
            if (have < need || have > need + TOLERANCE) {
                return "corner " + corner + " radius " + have + " is not " + need;
            }
            if (need > 0) {
                int[] at = actual.center[corner];
                int[] expect = want.center[corner];
                if (at == null || Math.abs(at[0] - expect[0]) > TOLERANCE || Math.abs(at[1] - expect[1]) > TOLERANCE) {
                    return "corner " + corner + " centre " + (at == null ? "none" : at[0] + "," + at[1]) + " is not "
                            + expect[0] + "," + expect[1];
                }
            }
        }
        if (actual.padding < want.padding || actual.padding > want.padding + TOLERANCE) {
            return "padding " + actual.padding + " is not " + want.padding;
        }
        return null;
    }

    private static String show(int[] r) {
        return r == null ? "none" : "[" + r[0] + "," + r[1] + " " + r[2] + "," + r[3] + "]";
    }
}
