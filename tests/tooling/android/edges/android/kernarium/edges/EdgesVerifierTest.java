// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

/**
 * The comparison of what a display shows with what a request requires (review R2 and its re-check): containment of
 * the required bounds on every side, at most two pixels of excess, nothing short, in the display's own mode and
 * rotation, on synthetic displays.
 */
public final class EdgesVerifierTest {
    private static int checks;

    private static void check(boolean condition, String what) {
        checks++;
        if (!condition) {
            throw new AssertionError(what);
        }
    }

    private static EdgesShape.Shape shape(String body, int width, int height) {
        EdgesRequest.Parsed parsed = EdgesRequest.parse("v=1 n=00000000 g=1 m=a " + body);
        EdgesShape.Display display = new EdgesShape.Display(width, height, 320);
        check(EdgesShape.legal(parsed.body, display), body + " is legal");
        return EdgesShape.build(parsed.body, display);
    }

    private static final String ISLAND = "top=0,28,200,73 bottom=322,68 rt=124 rb=124 pad=37";

    private static void accepts(EdgesShape.Shape shape, EdgesVerifier.Observed seen, String what) {
        String problem = EdgesVerifier.mismatch(shape, seen);
        check(problem == null, what + ": " + problem);
    }

    private static void refuses(EdgesShape.Shape shape, EdgesVerifier.Observed seen, String what) {
        check(EdgesVerifier.mismatch(shape, seen) != null, what);
    }

    private static void shifted(EdgesShape.Shape shape) {
        // The required top bound of a 200 wide piece on 804 px is x [302, 502).
        check(shape.top[0] == 302 && shape.top[2] == 502, "the required bound is [302, 502): " + shape.top[0] + " " + shape.top[2]);
        accepts(shape, EdgesVerifier.expected(shape, 0), "the exact display");
        // A capsule shifted sideways at the same size fails: its left edge is past the required one.
        EdgesVerifier.Observed seen = EdgesVerifier.expected(shape, 0);
        seen.bounds[1] = new int[] {303, 28, 503, 101};
        refuses(shape, seen, "shifted right by one pixel");
        seen.bounds[1] = new int[] {301, 28, 501, 101};
        refuses(shape, seen, "shifted left by one pixel (the right edge is short)");
        // One pixel short on any side.
        int[][] shortened = {{303, 28, 502, 101}, {302, 29, 502, 101}, {302, 28, 501, 101}, {302, 28, 502, 100}};
        for (int[] bound : shortened) {
            seen = EdgesVerifier.expected(shape, 0);
            seen.bounds[1] = bound;
            refuses(shape, seen, "one pixel short: " + java.util.Arrays.toString(bound));
        }
        // Up to two pixels of excess pass, three do not.
        int[][] excess = {{300, 26, 504, 103}, {301, 27, 503, 102}};
        for (int[] bound : excess) {
            seen = EdgesVerifier.expected(shape, 0);
            seen.bounds[1] = bound;
            accepts(shape, seen, "excess within two pixels: " + java.util.Arrays.toString(bound));
        }
        int[][] beyond = {{299, 28, 502, 101}, {302, 25, 502, 101}, {302, 28, 505, 101}, {302, 28, 502, 104}};
        for (int[] bound : beyond) {
            seen = EdgesVerifier.expected(shape, 0);
            seen.bounds[1] = bound;
            refuses(shape, seen, "three pixels of excess: " + java.util.Arrays.toString(bound));
        }
        // The edges swapped: the top piece reported on the bottom and the band on the top.
        seen = EdgesVerifier.expected(shape, 0);
        int[] top = seen.bounds[1];
        seen.bounds[1] = seen.bounds[3];
        seen.bounds[3] = top;
        refuses(shape, seen, "swapped edges");
        // A piece where none is required, and none where one is.
        seen = EdgesVerifier.expected(shape, 0);
        seen.bounds[0] = new int[] {0, 100, 20, 300};
        refuses(shape, seen, "a bound on the left edge");
        seen = EdgesVerifier.expected(shape, 0);
        seen.bounds[3] = null;
        refuses(shape, seen, "no bound where the band is required");
        seen = EdgesVerifier.expected(shape, 0);
        seen.bounds[1] = new int[] {0, 0, 0, 0};
        refuses(shape, seen, "an empty bound where a piece is required");
    }

    private static void insetsRadiiPadding(EdgesShape.Shape shape) {
        EdgesVerifier.Observed seen = EdgesVerifier.expected(shape, 0);
        seen.insets[1] -= 1;
        refuses(shape, seen, "a top inset one pixel short");
        seen = EdgesVerifier.expected(shape, 0);
        seen.insets[3] -= 1;
        refuses(shape, seen, "a bottom inset one pixel short");
        seen = EdgesVerifier.expected(shape, 0);
        seen.insets[1] += 2;
        accepts(shape, seen, "a top inset two pixels over");
        seen.insets[1] += 1;
        refuses(shape, seen, "a top inset three pixels over");
        for (int corner = 0; corner < 4; corner++) {
            seen = EdgesVerifier.expected(shape, 0);
            seen.radius[corner] -= 1;
            refuses(shape, seen, "corner " + corner + " one pixel short");
            seen = EdgesVerifier.expected(shape, 0);
            seen.radius[corner] += 2;
            seen.center[corner] = EdgesVerifier.cornerCenter(corner, seen.radius[corner], seen.width, seen.height);
            accepts(shape, seen, "corner " + corner + " two pixels over");
            seen.radius[corner] += 1;
            seen.center[corner] = EdgesVerifier.cornerCenter(corner, seen.radius[corner], seen.width, seen.height);
            refuses(shape, seen, "corner " + corner + " three pixels over");
        }
        // Corners swapped in place with equal radii: the centres tell.
        seen = EdgesVerifier.expected(shape, 0);
        int[] c0 = seen.center[0];
        seen.center[0] = seen.center[1];
        seen.center[1] = c0;
        refuses(shape, seen, "swapped corner centres");
        // The padding alone.
        seen = EdgesVerifier.expected(shape, 0);
        seen.padding -= 1;
        refuses(shape, seen, "padding one pixel short");
        seen = EdgesVerifier.expected(shape, 0);
        seen.padding += 2;
        accepts(shape, seen, "padding two pixels over");
        seen.padding += 1;
        refuses(shape, seen, "padding three pixels over");
    }

    private static void rotations(EdgesShape.Shape shape) {
        for (int rotation = 0; rotation < 4; rotation++) {
            EdgesVerifier.Observed seen = EdgesVerifier.expected(shape, rotation);
            accepts(shape, seen, "rotation " + rotation);
            boolean flipped = rotation % 2 == 1;
            check(seen.width == (flipped ? shape.height : shape.width), "the rotated width");
            // The top piece is on the edge the framework turns it to; no other edge holds a bound but the band's.
            int topEdge = EdgesVerifier.rotatedEdge(EdgesVerifier.TOP, rotation);
            int bandEdge = EdgesVerifier.rotatedEdge(EdgesVerifier.BOTTOM, rotation);
            for (int edge = 0; edge < 4; edge++) {
                check((seen.bounds[edge] != null) == (edge == topEdge || edge == bandEdge), "rotation " + rotation + " edge " + edge);
            }
            // The wrong rotation fails.
            EdgesVerifier.Observed wrong = EdgesVerifier.expected(shape, (rotation + 1) % 4);
            wrong.rotation = rotation;
            wrong.width = seen.width;
            wrong.height = seen.height;
            refuses(shape, wrong, "the shape turned the wrong way at rotation " + rotation);
        }
        // The framework turns by a quarter turn this way: the top piece goes to the left edge at rotation 90.
        check(EdgesVerifier.rotatedEdge(EdgesVerifier.TOP, 1) == EdgesVerifier.LEFT, "top to left at 90");
        check(EdgesVerifier.rotatedEdge(EdgesVerifier.TOP, 3) == EdgesVerifier.RIGHT, "top to right at 270");
        check(EdgesVerifier.rotatedEdge(EdgesVerifier.BOTTOM, 2) == EdgesVerifier.TOP, "bottom to top at 180");
        EdgesVerifier.Observed ninety = EdgesVerifier.expected(shape, 1);
        // RotationUtils.rotateBounds at 90: left = top, top = width - right, right = bottom, bottom = width - left.
        int[] left = ninety.bounds[EdgesVerifier.LEFT];
        check(left[0] == shape.top[1] && left[1] == shape.width - shape.top[2] && left[2] == shape.top[3]
                && left[3] == shape.width - shape.top[0], "the top piece turned to the left edge");
        // The display's size is the rotated one: a result in the wrong size fails.
        EdgesVerifier.Observed size = EdgesVerifier.expected(shape, 0);
        size.height -= 1;
        refuses(shape, size, "a display of another size");
    }

    private static void cornersOnly() {
        EdgesShape.Shape corners = shape("top=- bottom=- rt=64 rb=64 pad=19", 800, 1200);
        accepts(corners, EdgesVerifier.expected(corners, 0), "corners only");
        EdgesVerifier.Observed seen = EdgesVerifier.expected(corners, 0);
        seen.bounds[1] = new int[] {10, 0, 50, 30};
        refuses(corners, seen, "a bound where there is none");
        seen = EdgesVerifier.expected(corners, 0);
        seen.insets[1] = 3;
        refuses(corners, seen, "an inset where there is none (3 px over)");
    }

    private static void oddWidth() {
        // An odd difference between the display and a centred piece is widened to whole pixels, so the framework's
        // rounding of the path's bounds cannot fall short.
        EdgesShape.Display odd = new EdgesShape.Display(393, 852, 160);
        EdgesRequest.Parsed parsed = EdgesRequest.parse("v=1 n=00000000 g=1 m=a top=0,14,96,37 bottom=- rt=0 rb=0 pad=0");
        EdgesShape.Shape shape = EdgesShape.build(parsed.body, odd);
        check(shape.top[2] - shape.top[0] == 97 && shape.top[0] == 148, "widened to whole pixels: " + java.util.Arrays.toString(shape.top));
        accepts(shape, EdgesVerifier.expected(shape, 0), "the widened piece");
        EdgesVerifier.Observed seen = EdgesVerifier.expected(shape, 0);
        seen.bounds[1] = new int[] {148, 14, 244, 51};
        refuses(shape, seen, "the unwidened piece is short on the right");
    }

    private static final EdgesShape.Display BUILT = new EdgesShape.Display(804, 1748, 320);

    private static EdgesRequest.Body body() {
        return EdgesRequest.parse("v=1 n=00000000 g=1 m=a " + ISLAND).body;
    }

    private static EdgesVerifier.Target target() {
        return new EdgesVerifier.Target(body(), shape(ISLAND, 804, 1748), BUILT);
    }

    /** A reading of the shape of a mode, in the density it was built for, turned by the rotation. */
    private static EdgesVerifier.Observed reading(EdgesShape.Shape shape, int rotation, int density) {
        EdgesVerifier.Observed seen = EdgesVerifier.expected(shape, rotation);
        seen.densityDpi = density;
        return seen;
    }

    private static EdgesVerifier.Observed good() {
        return reading(shape(ISLAND, 804, 1748), 0, 320);
    }

    /** The display's own mode with a padding that is wrong: the body does not show. */
    private static EdgesVerifier.Observed broken() {
        EdgesVerifier.Observed seen = good();
        seen.padding += 9;
        return seen;
    }

    /** A reading that pairs the portrait size with a quarter turn: the landscape mode 1748x804, which takes no island. */
    private static EdgesVerifier.Observed torn() {
        EdgesVerifier.Observed seen = good();
        seen.rotation = 1;
        return seen;
    }

    /** The display's own mode with the padding of the next state: its reading spanned a change of the display. */
    private static EdgesVerifier.Observed spanning() {
        EdgesVerifier.Observed seen = good();
        seen.changed = true;
        return seen;
    }

    private static EdgesVerifier.Observed illegalAt(int width, int height) {
        EdgesVerifier.Observed seen = new EdgesVerifier.Observed();
        seen.width = width;
        seen.height = height;
        seen.densityDpi = 320;
        return seen;
    }

    private static int[] reads = new int[1];

    /** A source of readings: the given ones in order, then the last again. */
    private static java.util.function.Supplier<EdgesVerifier.Observed> readings(EdgesVerifier.Observed... seen) {
        reads[0] = 0;
        return () -> seen[Math.min(reads[0]++, seen.length - 1)];
    }

    private static EdgesVerifier.Result poll(EdgesVerifier.Tracker tracker, long now, EdgesVerifier.Observed... seen) {
        return tracker.step(readings(seen), now);
    }

    /** Review M1: a target follows the mode the display is in, for each rotation, and says when the body does not fit. */
    private static void targets() {
        EdgesVerifier.Target target = target();
        check(target.initialDisplay == BUILT, "the target keeps the display its shape was built for");
        check(poll(new EdgesVerifier.Tracker(target), 0, good()).shown(), "the mode the shape was built for");
        // The display is now 804x1700: what it shows is the shape of that mode, which is not the first shape.
        EdgesShape.Shape shorter = shape(ISLAND, 804, 1700);
        check(EdgesVerifier.mismatch(shape(ISLAND, 804, 1748), EdgesVerifier.expected(shorter, 0)) != null, "the two modes show different shapes");
        for (int rotation = 0; rotation < 4; rotation++) {
            EdgesVerifier.Result result = poll(new EdgesVerifier.Tracker(target()), 0, reading(shorter, rotation, 320));
            check(result != null && result.shown(), "the shape of the new mode, turned by " + rotation);
        }
        check(target.initialDisplay == BUILT, "and the initial display does not move with it");
        // A reading of the new mode that is wrong is not a verdict on the body: the display left the mode it was built for.
        EdgesVerifier.Observed wrong = reading(shorter, 0, 320);
        wrong.padding += 9;
        EdgesVerifier.Tracker tracker = new EdgesVerifier.Tracker(target());
        check(poll(tracker, 0, wrong) == null, "a wrong reading of the new mode is kept polling");
        EdgesVerifier.Result end = tracker.onTimeout(5000);
        check(end.inconclusive(), "and is no verdict at the end: " + end.text);
        // A mode that does not take the body (a large screen takes corners only): two readings that agree end it at once.
        EdgesVerifier.Observed large = illegalAt(1668, 2420);
        EdgesVerifier.Result outOfRange = poll(new EdgesVerifier.Tracker(target()), 0, large);
        check(outOfRange != null && outOfRange.inconclusive() && reads[0] == 2, "a mode that does not take the body is out of range");
    }

    /** Review N3: the density is part of what a built shape stands for, so a change of it is read, not remembered. */
    private static void density() {
        EdgesVerifier.Target target = target();
        // The display is resized to 900x1800 while the padding settles: the shape is built again for that size.
        EdgesShape.Display resized = new EdgesShape.Display(900, 1800, 320);
        check(target.shapeFor(resized) != null && target.shape().width == 900, "the shape is built for the new size");
        // Then the density drops to 200 dpi at that size: a smallest width of 720 dp, a large screen, which takes corners only.
        EdgesShape.Display sparse = new EdgesShape.Display(900, 1800, 200);
        check(target.shapeFor(sparse) == null, "a density that makes the display a large screen does not take the island");
        EdgesVerifier.Result result = poll(new EdgesVerifier.Tracker(target), 0, reading(shape(ISLAND, 900, 1800), 0, 200));
        check(result != null && result.inconclusive(), "a reading at the new density is out of range, not a shape that settled");
        // The same size at another density that still takes the body builds the shape again for it.
        EdgesVerifier.Target fresh = target();
        check(fresh.shapeFor(new EdgesShape.Display(804, 1748, 480)) != null, "a density that still takes the body");
        check(fresh.shapeFor(new EdgesShape.Display(804, 1748, 200)) == null, "804x1748 at 200 dpi is 643 dp wide and takes no island");
    }

    /** Invariant I10: the three classes and their rule for the end of the time. */
    private static void tracker() {
        // A display that stays the initial mode and stays wrong fails at the end, after any number of polls.
        EdgesVerifier.Tracker steady = new EdgesVerifier.Tracker(target());
        for (long now = 0; now < 5000; now += 100) {
            check(poll(steady, now, broken()) == null, "a mismatch on the initial mode is not final before the end");
        }
        EdgesVerifier.Result result = steady.onTimeout(5000);
        check(result.failed() && result.text != null, "steady mismatch on the initial mode is a failure: " + result.text);
        // A reading with no polls at all is no verdict on the body.
        check(new EdgesVerifier.Tracker(target()).onTimeout(5000).inconclusive(), "a display that was never read is inconclusive");
        // One torn reading: on a display that shows the shape it is read again and verified; on a broken one it still fails.
        EdgesVerifier.Tracker onGood = new EdgesVerifier.Tracker(target());
        result = poll(onGood, 0, torn(), good());
        check(result != null && result.shown() && reads[0] == 2, "a torn reading on a good shape is read again and verified");
        EdgesVerifier.Tracker onBroken = new EdgesVerifier.Tracker(target());
        check(poll(onBroken, 0, torn(), broken()) == null, "a torn reading on a broken shape is not a verdict");
        check(onBroken.onTimeout(5000).failed(), "and does not hide that the shape is broken");
        // Two readings that agree that the body does not fit are final at once and read once each.
        result = poll(new EdgesVerifier.Tracker(target()), 0, torn(), torn());
        check(result != null && result.inconclusive() && reads[0] == 2, "two agreeing illegal readings are inconclusive at once");
        // Codex review 5, M1: a reading that spans a change of the display is no state of it, whatever it shows. A good-looking one is
        // read again; two in a row end the poll with no verdict; a broken one that follows still fails.
        result = poll(new EdgesVerifier.Tracker(target()), 0, spanning(), good());
        check(result != null && result.shown() && reads[0] == 2, "a reading that spanned a change is read again, and the next one is the shape");
        EdgesVerifier.Tracker spanned = new EdgesVerifier.Tracker(target());
        check(poll(spanned, 0, spanning(), spanning()) == null && reads[0] == 2, "two readings that spanned a change are no verdict");
        check(spanned.onTimeout(5000).inconclusive(), "and the end of the time on them is no verdict on the body");
        EdgesVerifier.Tracker spanningThenBroken = new EdgesVerifier.Tracker(target());
        check(poll(spanningThenBroken, 0, spanning(), broken()) == null, "a reading that spanned a change, then a broken one, is not final");
        check(spanningThenBroken.onTimeout(5000).failed(), "and the broken one is the body's failure when the time is out");
        EdgesVerifier.Tracker spanOnly = new EdgesVerifier.Tracker(target());
        check(spanned.step(readings(spanning(), good()), 0, () -> false) == null && reads[0] == 1,
                "with no time left a reading that spanned a change is not read again");
        check(spanOnly.step(readings(good()), 0, () -> false).shown() && reads[0] == 1, "a reading of one state needs no second read");
        EdgesVerifier.Observed spanningMode = illegalAt(1748, 804);
        spanningMode.changed = true;
        check(new EdgesVerifier.Tracker(target()).step(readings(torn(), spanningMode), 0) == null,
                "the second reading of a torn mode that spanned a change is not a verdict either");
        // Review F4: the last polls read 1748x804 and then 1800x900, both modes that take no island.
        EdgesVerifier.Tracker changing = new EdgesVerifier.Tracker(target());
        check(poll(changing, 0, broken()) == null, "a mismatch first");
        check(poll(changing, 4900, torn(), illegalAt(1800, 900)) == null, "two illegal readings of different modes are not final");
        result = changing.onTimeout(5000);
        check(result.inconclusive(), "and the end of the time is no verdict on the body: " + result.text);
        // The parity flip: the width goes from 804 to 805, a mode the island still fits, whose shape the display does not show.
        EdgesShape.Shape flipped = shape(ISLAND, 805, 1748);
        EdgesVerifier.Observed oneOff = reading(flipped, 0, 320);
        oneOff.padding += 9;
        EdgesVerifier.Tracker parity = new EdgesVerifier.Tracker(target());
        check(poll(parity, 0, oneOff) == null, "a mismatch on a mode that is not the initial one is not final");
        check(parity.onTimeout(5000).inconclusive(), "and ends inconclusive, so that a body is not blamed for a resize");
        // A resize that came back to the initial mode: inconclusive until it has been back for the settle time.
        EdgesVerifier.Tracker late = new EdgesVerifier.Tracker(target());
        check(poll(late, 0, oneOff) == null, "the display left the initial mode");
        check(poll(late, 4000, broken()) == null, "and came back to it");
        check(late.onTimeout(5000).inconclusive(), "back for less than the settle time: inconclusive");
        EdgesVerifier.Tracker settled = new EdgesVerifier.Tracker(target());
        check(poll(settled, 0, oneOff) == null, "the display left the initial mode");
        check(poll(settled, 2500, broken()) == null, "and came back to it");
        check(poll(settled, 3000, broken()) == null, "and stayed");
        result = settled.onTimeout(5000);
        check(result.failed(), "back for at least the settle time: the body's own failure: " + result.text);
        // A display that was wrong on its initial mode, left it and came back has not been back for the settle time.
        EdgesVerifier.Tracker returned = new EdgesVerifier.Tracker(target());
        check(poll(returned, 0, broken()) == null, "wrong on the initial mode");
        check(poll(returned, 1000, oneOff) == null, "it left the mode");
        check(poll(returned, 4000, broken()) == null, "and came back late");
        check(returned.onTimeout(5000).inconclusive(), "the time on the initial mode counts from the return, not from the first poll");
        // A display that came back and left again is not settled.
        EdgesVerifier.Tracker restless = new EdgesVerifier.Tracker(target());
        poll(restless, 0, broken());
        poll(restless, 1000, oneOff);
        check(restless.onTimeout(5000).inconclusive(), "the last poll was on another mode: inconclusive");
    }


    /** A clock the reads and the waits move, and the readings of a display that takes time to read. */
    private static final class Script {
        long now = 10000;
        final long cost;
        final java.util.List<Long> starts = new java.util.ArrayList<>();
        final java.util.List<Long> ends = new java.util.ArrayList<>();
        final EdgesVerifier.Observed[] seen;
        int waits;
        boolean interruptAtWait;

        Script(long cost, EdgesVerifier.Observed... seen) {
            this.cost = cost;
            this.seen = seen;
        }

        EdgesVerifier.Observed read() {
            starts.add(now);
            now += cost;
            ends.add(now);
            return seen[Math.min(starts.size() - 1, seen.length - 1)];
        }

        boolean pause(long millis) {
            waits++;
            if (interruptAtWait) {
                return false;
            }
            now += millis;
            return true;
        }

        EdgesVerifier.Result poll(long timeout, boolean strict) {
            return EdgesVerifier.poll(target(), this::read, () -> now, this::pause, timeout, strict);
        }
    }

    /**
     * The loop that waits for a display: no reading starts once the time is out, a read in progress ends the poll at most one
     * read after it, and a check's matching read that arrives after the time is no answer. (Review M2: four mismatching reads of
     * 840 ms in a 2 s check ended at 3.7 s, and a matching read that took 3.25 s was taken as the shape.)
     */
    private static void polling() {
        // Ordinary reads: a display that shows the shape is read once; one that does not is read at each poll until the time is out.
        Script quick = new Script(0, good());
        check(quick.poll(2000, true).shown() && quick.starts.size() == 1 && quick.waits == 0, "a matching display is read once");
        Script steady = new Script(0, broken());
        EdgesVerifier.Result result = steady.poll(2000, true);
        check(result.failed() && steady.starts.size() == 20 && steady.now == 12000, "a check reads at each poll up to the time, not at it: "
                + steady.starts.size() + " reads, ended at +" + (steady.now - 10000));
        steady = new Script(0, broken());
        result = steady.poll(2000, false);
        check(result.failed() && steady.starts.size() == 21 && steady.now == 12000, "a verification reads once more at the time itself: "
                + steady.starts.size() + " reads");
        // Four mismatching reads of 840 ms: none starts after the time, and the poll ends at most one read after it.
        for (boolean strict : new boolean[] {true, false}) {
            Script slow = new Script(840, broken());
            result = slow.poll(2000, strict);
            for (long start : slow.starts) {
                check(start - 10000 <= 2000 && (!strict || start - 10000 < 2000), "no read starts after the time: " + (start - 10000));
            }
            check(slow.now - 10000 <= 2000 + 840, "ended within the time and one read: +" + (slow.now - 10000) + " (strict " + strict + ")");
            check(slow.starts.size() == 3 && !result.shown(), "three reads, no shape: " + slow.starts.size());
        }
        // The same display under a boot read's time of one second: two reads, ended before 1840 ms.
        Script boot = new Script(840, broken());
        result = boot.poll(1000, true);
        check(boot.starts.size() == 2 && boot.now - 10000 <= 1000 + 840 && !result.shown(), "a 1 s read of a slow display costs at most 1840 ms: +"
                + (boot.now - 10000));
        // A matching read that arrives after the time is no shape for a check, and is for a verification, which has no one waiting.
        Script late = new Script(3250, good());
        result = late.poll(2000, true);
        check(result.inconclusive() && !result.shown(), "a matching read that took 3.25 s is no answer to a 2 s check: " + result.text);
        late = new Script(3250, good());
        check(late.poll(5000, false).shown(), "within the time of a verification the same read is the shape");
        late = new Script(3250, good());
        check(late.poll(2000, false).shown(), "and a verification that is read late is still read");
        // A read that matches in time is the shape, whatever the cost, up to the time.
        check(new Script(1999, good()).poll(2000, true).shown(), "a read that ends within the time is the shape");
        // A reading that does not fit the mode is read again only while there is time: after the time it is no verdict on the body.
        Script torn = new Script(300, torn(), torn());
        result = torn.poll(200, true);
        check(result.inconclusive() && torn.starts.size() == 1, "no second read after the time: " + torn.starts.size() + " reads");
        torn = new Script(0, torn(), good());
        result = torn.poll(200, true);
        check(result.shown() && torn.starts.size() == 2, "with time left the torn reading is read again and is the shape");
        // Codex review 5, M2: a deadline that was spent before the poll began (a call that came first took the time) leaves nothing to
        // read with: no read starts, and the poll says the display was not read.
        final Script spent = new Script(0, good());
        result = EdgesVerifier.pollUntil(target(), spent::read, () -> spent.now, spent::pause, spent.now - 400, true);
        check(result.inconclusive() && spent.starts.isEmpty() && spent.waits == 0, "a strict poll past its deadline reads nothing: " + result.text);
        final Script spentToo = new Script(0, good());
        result = EdgesVerifier.pollUntil(target(), spentToo::read, () -> spentToo.now, spentToo::pause, spentToo.now - 1, false);
        check(result.inconclusive() && spentToo.starts.isEmpty(), "nor does a verification's past its deadline");
        final Script atIt = new Script(0, good());
        check(EdgesVerifier.pollUntil(target(), atIt::read, () -> atIt.now, atIt::pause, atIt.now, false).shown(),
                "a verification reads at its deadline itself, as it always did");
        final Script ahead = new Script(0, good());
        check(EdgesVerifier.pollUntil(target(), ahead::read, () -> ahead.now, ahead::pause, ahead.now + 600, true).shown() && ahead.starts.size() == 1,
                "a deadline in the future is read once when the display shows the shape");
        // The wait ends the poll when it is interrupted, with the verdict of the time that ran out.
        Script interrupted = new Script(0, broken());
        interrupted.interruptAtWait = true;
        result = interrupted.poll(2000, true);
        check(result.inconclusive() || result.failed(), "an interrupted wait ends the poll");
        check(interrupted.starts.size() == 1, "after one read");
    }

    public static void main(String[] args) {
        targets();
        polling();
        density();
        tracker();
        EdgesShape.Shape island = shape(ISLAND, 804, 1748);
        shifted(island);
        insetsRadiiPadding(island);
        rotations(island);
        cornersOnly();
        oddWidth();
        System.out.println(checks + " checks");
        System.out.println("PASS");
    }
}
