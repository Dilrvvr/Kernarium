// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * A device for the helper's tests: the fake platform, the durable store, and an engine over both that a "restart"
 * replaces, and the invariants that every test class holds the engine to (the design's I1 to I11, and that an
 * unverified shape is never left enabled when nothing is owed).
 */
final class Rig {
    static final String ISLAND = "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37";
    static final String ISLAND_RIGHT = "top=3,28,189,73 bottom=322,68 rt=124 rb=124 pad=37";
    static final String CORNERS = "top=- bottom=- rt=64 rb=64 pad=19";
    /** No cutout, no radius, no padding: what the display shows when no overlay says anything. */
    static final String FLAT = "top=- bottom=- rt=0 rb=0 pad=0";

    final FakePorts ports = new FakePorts();
    final MemoryStore store = new MemoryStore();
    EdgesState durable;
    EdgesEngine engine;
    int ids;
    /** A new process has not reconciled yet: its first request does, before it is handled. */
    boolean cold = true;
    /** The bodies that may be quarantined, by the canonical body: those a verification failed or a trial interrupted. */
    final Set<String> mayBeQuarantined = new HashSet<>();
    /** Whether a test changed the slots from outside the helper, which the invariant about the slots in force allows for. */
    boolean outsideTouched;
    /**
     * The boots in which a charge may have been lost with the process: the ledger is best effort across a kill of the
     * helper that came after a write that failed, so neither the bound nor the ledger's coverage is held to those.
     */
    final Set<String> lossyBoots = new HashSet<>();

    Rig() {
        durable = new EdgesState(store);
        engine = new EdgesEngine(ports, durable);
    }

    /** A killed and restarted process: a new engine over the same platform and what the storage holds. */
    void restart() {
        store.reload();
        durable = new EdgesState(store);
        engine = new EdgesEngine(ports, durable);
        cold = true;
    }

    /**
     * The machine stopped hard, then started: the process is new, the boot is another and the answer property is
     * empty, and the overlays named lose their files (the overlay manager still lists them as they were), as when
     * their writeback did not happen before the stop.
     */
    void hardStop(String... lost) {
        hardStop(lost, new String[0]);
    }

    /** As {@link #hardStop(String...)}; the overlays in {@code stale} keep the files of their earlier registration instead. */
    void hardStop(String[] lost, String[] stale) {
        hardStops++;
        for (String slot : lost) {
            ports.loseFiles(slot);
        }
        for (String slot : stale) {
            ports.revertFiles(slot);
        }
        restart();
        ports.boot = "boot-hard-" + hardStops;
        ports.answer = "";
    }

    /** The hard stops so far: each is a boot of its own. */
    int hardStops;

    /** Every body a request carried, by its digest: what an answer's digest names, for a test's own oracle. */
    final Map<String, String> sentBodies = new HashMap<>();

    /** The shape that a body has in the display now, for a test that registers a slot of its own. */
    EdgesShape.Shape shapeOf(String body) {
        return EdgesShape.build(EdgesRequest.parse("v=1 n=00000000 g=1 m=a " + body).body, ports.display);
    }

    /**
     * I11, from the platform and not from the helper's record: a boot answer of "applied" names the digest of a body that
     * a request carried, and the display shows that body's shape now (what {@link FakePorts#displayNow} gives is what
     * {@link EdgesVerifier#expected} says of the shape the body has in the display's mode). An overlay with empty files
     * shows nothing, and one with the files of another body shows another shape: neither is the body the answer names.
     */
    void bootAnswerIsHonest(String when) {
        String answer = ports.answer;
        if (!answer.startsWith("v=1 n=boot ") || !answer.endsWith("s=applied")) {
            return;
        }
        String digest = field(answer, "d=");
        String body = sentBodies.get(digest);
        if (body == null) {
            fail(when, "I11: the boot answer names a digest that no request carried: " + answer);
        }
        EdgesShape.Shape shape = shapeOf(body);
        if (shape == null) {
            fail(when, "I11: the boot answer is applied for a body the display's mode cannot carry: " + answer);
        }
        EdgesVerifier.Observed want = EdgesVerifier.expected(shape, ports.rotation);
        EdgesVerifier.Observed have = ports.displayNow();
        if (!java.util.Arrays.deepEquals(want.bounds, have.bounds) || !java.util.Arrays.equals(want.insets, have.insets)
                || !java.util.Arrays.equals(want.radius, have.radius) || !java.util.Arrays.deepEquals(want.center, have.center)
                || want.padding != have.padding || want.width != have.width || want.height != have.height) {
            fail(when, "I11: the boot answer is applied for " + body + " and the display shows something else: " + answer + " "
                    + describe());
        }
    }

    /** A killer wired to the platform and the store, so that a test can stop the process at an effect. */
    Killer killer() {
        Killer killer = new Killer();
        ports.killer = killer;
        store.killer = killer;
        return killer;
    }

    /** Runs the request and returns whether the process was killed in the middle of it. */
    boolean sendKilled(String mode, String body) {
        try {
            send(mode, body);
            return false;
        } catch (FakePorts.Crash crash) {
            return true;
        }
    }

    static String canonical(String body) {
        return EdgesRequest.parse("v=1 n=00000000 g=1 m=a " + body).canonical();
    }

    static String digest(String body) {
        return EdgesRequest.digest(canonical(body));
    }

    /** Sends a request: the next id, the key set, the job run. The handling of a check is read-only (see {@link FakePorts#writeAnswer}). */
    String send(String mode, String body) {
        if (!body.equals("off")) {
            String canonical = canonical(body);
            sentBodies.put(EdgesRequest.digest(canonical), canonical);
        }
        String id = String.format("%08x", ++ids);
        ports.request = "v=1 n=" + id + " g=" + ids + " m=" + mode + " " + body;
        // A new process settles what a crash left inside the run itself: its own entry point asks for the wake first.
        cold = false;
        try {
            engine.run();
        } finally {
            ports.readOnly = false;
        }
        if (ports.verificationsBegun != ports.verificationsClosed) {
            throw new AssertionError("every verification begun is closed");
        }
        return id;
    }

    /** The final state of the last request, from the last answer written. */
    String state() {
        String last = ports.answer;
        return last.substring(last.lastIndexOf("s=") + 2);
    }

    String apply(String body) {
        send("a", body);
        return state();
    }

    /** Applies after the spacing, so that a test that does not test it is not slowed by it. */
    void later(long millis) {
        ports.clock += millis;
    }

    /** Applies and says the state, noting the bodies a quarantine may follow. */
    String applyNoting(String body) {
        String state = apply(body);
        if (state.equals("error:verify")) {
            mayBeQuarantined.add(canonical(body));
        }
        return state;
    }

    boolean quarantined(String body) {
        return durable.quarantined(canonical(body), ports.fingerprint, ports.boot);
    }

    int pendings() {
        int n = 0;
        for (String answer : ports.answers) {
            if (answer.endsWith("s=pending")) {
                n++;
            }
        }
        return n;
    }

    /** Whether nothing was registered, unregistered or committed from the log index on. */
    boolean noTransaction(int from) {
        for (String entry : ports.log.subList(from, ports.log.size())) {
            if (entry.startsWith("commit") || entry.startsWith("register") || entry.startsWith("unregister")) {
                return false;
            }
        }
        return true;
    }

    int enabledCount() {
        EdgesPorts.Slots s = ports.slots();
        return (s.enabledA ? 1 : 0) + (s.enabledB ? 1 : 0);
    }

    // ---- the invariants

    private static void fail(String when, String what) {
        throw new AssertionError(when + ": " + what);
    }

    /**
     * What must hold at any quiet moment, between operations: I1 (at most twelve visible changes by the helper in any
     * ten minutes of one boot, counted from what the display showed, not from the calls), I2 (a new shape is put in
     * force five seconds after the commit before it), I3 (the ledger holds at least the visible changes of the
     * window), I4 (one final answer per id), I5 (what the process reads is what the disk holds), I7 (no call that
     * breaks the helper's own rules). With {@code settledByNow}, also that nothing is left owed and that what is enabled
     * is the slot in force.
     */
    void invariants(String when, boolean settledByNow) {
        long window = EdgesState.CHURN_WINDOW_MILLIS;
        List<Long> visible = ports.visible;
        for (int i = 0; i < visible.size(); i++) {
            int count = 0;
            for (int j = 0; j <= i; j++) {
                if (visible.get(i) - visible.get(j) < window && ports.visibleBoot.get(i).equals(ports.visibleBoot.get(j))) {
                    count++;
                }
            }
            if (count > EdgesEngine.CHURN_LIMIT && !lossyBoots.contains(ports.visibleBoot.get(i))) {
                fail(when, "I1: " + count + " visible changes in ten minutes of one boot, ending at " + visible.get(i));
            }
        }
        for (int i = 1; i < ports.commitFacts.size(); i++) {
            long[] fact = ports.commitFacts.get(i);
            int before = i - 1;
            while (before >= 0 && !ports.commitBoots.get(before).equals(ports.commitBoots.get(i))) {
                before--;
            }
            if (before >= 0 && fact[1] == 1 && fact[0] - ports.commitFacts.get(before)[0] < EdgesEngine.COMMIT_SPACING_MILLIS) {
                fail(when, "I2: a new shape at " + fact[0] + " after a commit at " + ports.commitFacts.get(before)[0] + " of the same boot");
            }
        }
        if (!store.disk.equals(store.cache) && !store.ambiguous) {
            fail(when, "I5: the process reads what the disk does not hold");
        }
        if (!ports.violations.isEmpty()) {
            fail(when, "I7: " + ports.violations);
        }
        finalAnswers(when);
        if (settledByNow) {
            owedSettled(when);
        }
    }

    /** I3, which only holds once the process that made the commits has settled them: the ledger covers the window. */
    void ledgerCovers(String when) {
        long now = ports.clock;
        String boot = ports.boot;
        if (lossyBoots.contains(boot)) {
            return;
        }
        int visibleNow = 0;
        for (int i = 0; i < ports.visible.size(); i++) {
            if (ports.visibleBoot.get(i).equals(boot) && now - ports.visible.get(i) < EdgesState.CHURN_WINDOW_MILLIS) {
                visibleNow++;
            }
        }
        int ledger = durable.activeCount(now, boot);
        if (ledger < visibleNow) {
            fail(when, "I3: the ledger holds " + ledger + " but the display changed " + visibleNow + " times in the window");
        }
    }

    /** What the host is answered: every state a line may end in. */
    static final Set<String> VOCABULARY = new HashSet<>(java.util.Arrays.asList("pending", "applied", "off", "lost",
            "refused:range", "refused:busy", "refused:quarantined", "refused:syntax", "refused:version", "error:commit",
            "error:verify"));

    /** I4: at most one distinct final line per id, and no pending after it; every line ends in a state of the vocabulary. */
    private void finalAnswers(String when) {
        Map<String, String> finals = new HashMap<>();
        for (String line : ports.answers) {
            String id = field(line, "n=");
            String state = line.substring(line.lastIndexOf("s=") + 2);
            if (!VOCABULARY.contains(state)) {
                fail(when, "I4: an answer that is not in the vocabulary: " + line);
            }
            if (id.equals("boot") || id.equals("-")) {
                continue;
            }
            String earlier = finals.get(id);
            if (state.equals("pending")) {
                if (earlier != null) {
                    fail(when, "I4: pending after the final answer of " + id + ": " + earlier);
                }
            } else if (earlier == null) {
                finals.put(id, line);
            } else if (!earlier.equals(line)) {
                fail(when, "I4: two final answers for " + id + ": " + earlier + " and " + line);
            }
        }
    }

    private static String field(String line, String name) {
        int at = line.indexOf(name) + name.length();
        int end = line.indexOf(' ', at);
        return line.substring(at, end < 0 ? line.length() : end);
    }

    /**
     * When nothing is owed: the phase is settled, no trial is recorded, and every slot that is enabled is the one in
     * force (unless a test changed the slots from outside).
     */
    private void owedSettled(String when) {
        EdgesState.Phase phase = durable.phase();
        if (!phase.settled()) {
            fail(when, "a phase that is owed work is left: " + phase);
        }
        if (durable.trial() != null) {
            fail(when, "a trial is left");
        }
        slotsMatchTheShapeInForce(when);
    }

    /**
     * Nothing owed means no unverified shape is left enabled: when the phase is settled and no trial is recorded, every
     * slot that is enabled is the one in force, and the one in force is enabled (unless a test changed the slots from
     * outside).
     */
    void slotsMatchTheShapeInForce(String when) {
        if (outsideTouched || !durable.phase().settled() || durable.trial() != null) {
            return;
        }
        String good = durable.goodSlot();
        EdgesPorts.Slots slots = ports.slots();
        for (String slot : new String[] {EdgesEngine.SLOT_A, EdgesEngine.SLOT_B}) {
            if (slots.enabled(slot) && !slot.equals(good)) {
                fail(when, "the slot " + slot + " is enabled and is not the slot in force (" + good + ")");
            }
        }
        if (good != null && !slots.enabled(good)) {
            fail(when, "the slot in force " + good + " is not enabled");
        }
    }

    /** I9: only a body that failed, or whose trial was interrupted, is quarantined. */
    void quarantinesAreEarned(String when, String... bodies) {
        for (String body : bodies) {
            String canonical = canonical(body);
            if (durable.quarantined(canonical, ports.fingerprint, ports.boot) && !mayBeQuarantined.contains(canonical)) {
                fail(when, "I9: " + canonical + " is quarantined and nothing earned it");
            }
        }
    }

    /** The slots, as a sorted description for messages. */
    String describe() {
        EdgesPorts.Slots s = ports.slots();
        List<String> out = new ArrayList<>();
        out.add("A " + (s.existsA ? (s.enabledA ? "on" : "off") : "-"));
        out.add("B " + (s.existsB ? (s.enabledB ? "on" : "off") : "-"));
        out.add("phase " + durable.phase());
        return String.join(", ", out);
    }
}
