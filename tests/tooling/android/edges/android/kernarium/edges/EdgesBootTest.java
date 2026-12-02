// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

/**
 * The shape at boot, as the overlay manager decides it ({@link EdgesBoot#decide}): no value, the length and the bytes
 * that a tab-separated fixture cannot hold, and the boot-loop guard. The rows of the golden fixture are read by
 * {@link EdgesRequestTest}; this test holds what they cannot.
 *
 * <p>The guard's contract: a shape that is applied is written down before it is enabled, and what is written is cleared
 * when the boot reaches completion. A value that crashes system_server is therefore applied once; the restarted
 * system_server finds its digest and applies nothing, so the boot goes on without it and the crash cannot repeat.
 */
public final class EdgesBootTest {
    /** The island of the golden file on the 804 x 1748 display at 320 dpi. */
    private static final String ISLAND = "1/804x1748/0,28,189,73/322,68/124/124/37";
    private static final String ISLAND_DIGEST = "0a829a34";
    private static final int[] PHONE = {804, 1748, 320};

    private static int checks;

    private static void check(boolean condition, String what) {
        checks++;
        if (!condition) {
            throw new AssertionError(what);
        }
    }

    private static void same(Object expected, Object actual, String what) {
        check(expected == null ? actual == null : expected.equals(actual), what + ": expected <" + expected + "> but was <" + actual + ">");
    }

    /** The guard in memory, with the writes and the clears counted. */
    private static final class MemoryGuard implements EdgesBoot.Guard {
        String held;
        boolean failWrite;
        int writes;
        int clears;

        @Override
        public String read() {
            return held;
        }

        @Override
        public boolean write(String digest) {
            writes++;
            if (failWrite) {
                return false;
            }
            held = digest;
            return true;
        }

        @Override
        public void clear() {
            clears++;
            held = null;
        }
    }

    private static EdgesBoot.Decision decide(String value, EdgesBoot.Guard guard) {
        return EdgesBoot.decide(value, PHONE[0], PHONE[1], PHONE[2], PHONE[0], PHONE[1], guard);
    }

    private static void none() {
        MemoryGuard guard = new MemoryGuard();
        for (String value : new String[] {null, ""}) {
            EdgesBoot.Decision d = decide(value, guard);
            same("none", d.state, "no value is none");
            check(!d.applies(), "no value applies nothing");
            same(null, d.digest, "no value has no digest");
        }
        same(0, guard.writes, "no value writes no guard");
        same(null, EdgesBoot.canonical(null), "the helper reads no canonical body of no value");
        same(null, EdgesBoot.canonical(""), "the helper reads no canonical body of an empty value");
        same("top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37", EdgesBoot.canonical(ISLAND), "the helper's canonical body");
    }

    private static void bytes() {
        // Length is in bytes of UTF-8, so a value of 41 two-byte characters is refused as size where 40 (80 bytes) are syntax.
        StringBuilder forty = new StringBuilder();
        for (int i = 0; i < 40; i++) {
            forty.append('é');
        }
        same("invalid:syntax", decide(forty.toString(), null).state, "80 bytes of two-byte characters");
        same("invalid:size", decide(forty + "é", null).state, "82 bytes of two-byte characters");
        same("invalid:syntax", decide("1/804x1748/-/-/0/0/0\u0000", null).state, "a NUL byte");
        same("invalid:syntax", decide("1/804x1748/-/-/0/0/0\t", null).state, "a tab");
        same("invalid:syntax", decide("1/804x1748/-/-/0/0/0\n", null).state, "a newline");
        same("invalid:syntax", decide("1/804x1748/-/-/0/0/٠", null).state, "an Arabic-Indic digit");
        same("invalid:syntax", decide("1/804x1748/-/-/0/0/0=", null).state, "an equal sign");
        same("invalid:syntax", decide("1/804x1748/-/-/0/0/0\u007f", null).state, "a delete");
        // The longest value of the grammar is 70 bytes and is taken; 80 is the cap.
        same("invalid:size", decide(ISLAND + "                                                                                ", null).state, "past the cap");
    }

    private static void display() {
        // The size must be the display's own, and the body must be legal on it, whatever the grammar says.
        same("invalid:range", EdgesBoot.decide(ISLAND, 780, 1688, 320, 780, 1688, null).state, "another display's size");
        same("invalid:range", EdgesBoot.decide(ISLAND, 804, 1748, 0, 804, 1748, null).state, "a display with no density");
        EdgesBoot.Decision proportional = EdgesBoot.decide(ISLAND, 804, 1748, 320, 1608, 3496, null);
        check(proportional.applies(), "a display with a proportional larger mode takes the value, scaled in the largest mode's pixels");
        // The cutout string is in the pixels of the largest mode, the same string the helper builds.
        EdgesShape.Display d = new EdgesShape.Display(804, 1748, 320, 1608, 3496);
        EdgesRequest.Parsed request = EdgesRequest.parse("v=1 n=00000000 g=1 m=a top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37");
        same(EdgesShape.build(request.body, d).cutout, proportional.cutout, "the helper's string for the same display");
        // A display whose modes are not proportional cannot be told the shape.
        same("invalid:range", EdgesBoot.decide(ISLAND, 804, 1748, 320, 2000, 3496, null).state, "modes that are not proportional");
    }

    private static void guard() {
        MemoryGuard guard = new MemoryGuard();
        // A boot applies the shape and the guard holds its digest before the caller acts.
        EdgesBoot.Decision first = decide(ISLAND, guard);
        same("applied:" + ISLAND_DIGEST, first.state, "the first boot applies");
        check(first.applies(), "the first boot applies the shape");
        same(ISLAND_DIGEST, guard.held, "the guard holds the digest");
        same(1, guard.writes, "one write");
        // The boot does not reach completion: system_server is restarted, and the same value finds its digest.
        EdgesBoot.Decision loop = decide(ISLAND, guard);
        same("invalid:loop", loop.state, "the restarted boot finds the loop");
        check(!loop.applies(), "the restarted boot applies nothing");
        same(1, guard.writes, "the loop writes nothing");
        same(ISLAND_DIGEST, guard.held, "the loop leaves the digest");
        // Another restart of the same boot still applies nothing.
        same("invalid:loop", decide(ISLAND, guard).state, "a second restart");
        // Another shape in a boot whose guard holds an earlier digest is not a loop, and replaces the digest.
        EdgesBoot.Decision other = decide("1/804x1748/-/-/124/124/37", guard);
        check(other.applies(), "another shape applies");
        check(!ISLAND_DIGEST.equals(guard.held), "the guard holds the other digest");
        // The boot reaches completion: the guard is clear and the value applies again at the next boot.
        EdgesBoot.completed(guard);
        same(null, guard.held, "completion clears the guard");
        same("applied:" + ISLAND_DIGEST, decide(ISLAND, guard).state, "the next boot applies it again");
        // A value that is not taken never touches the guard.
        MemoryGuard untouched = new MemoryGuard();
        untouched.held = "deadbeef";
        same("none", decide("", untouched).state, "none");
        same("invalid:syntax", decide("garbage", untouched).state, "syntax");
        same("invalid:range", EdgesBoot.decide(ISLAND, 780, 1688, 320, 780, 1688, untouched).state, "range");
        same("deadbeef", untouched.held, "an untaken value leaves what the guard holds");
        same(0, untouched.writes, "and writes nothing");
        // A guard that cannot be written is no guard: nothing is applied.
        MemoryGuard broken = new MemoryGuard();
        broken.failWrite = true;
        EdgesBoot.Decision unguarded = decide(ISLAND, broken);
        same("invalid:error", unguarded.state, "a guard that cannot be written");
        check(!unguarded.applies(), "and nothing is applied");
        // No guard at all (a test tool): the value applies.
        check(decide(ISLAND, null).applies(), "no guard applies");
    }

    /**
     * A value that crashes system_server, over many boots: the crash happens when the shape is applied. Each boot is
     * a chain of restarts until one reaches completion; the guard bounds the chain at one crash, and the boot after a
     * completed one applies the value, and crashes, again.
     */
    private static void crashLoop() {
        MemoryGuard guard = new MemoryGuard();
        int crashes = 0;
        for (int boot = 0; boot < 20; boot++) {
            int restarts = 0;
            while (true) {
                EdgesBoot.Decision d = decide(ISLAND, guard);
                if (d.applies()) {
                    // The shape crashes system_server before boot completion.
                    crashes++;
                    restarts++;
                    check(restarts < 3, "the chain of restarts is bounded");
                    continue;
                }
                same("invalid:loop", d.state, "the restart after the crash");
                break;
            }
            EdgesBoot.completed(guard);
            same(null, guard.held, "the boot completed");
            same(1, restarts, "one crash per boot, never a loop");
        }
        same(20, crashes, "one crash for each of the 20 boots");
    }

    public static void main(String[] args) {
        none();
        bytes();
        display();
        guard();
        crashLoop();
        System.out.println("checks: " + checks);
        System.out.println("PASS");
    }
}
