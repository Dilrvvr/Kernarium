// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

/**
 * The helper takes over what the overlay manager did at boot ({@link EdgesEngine}'s adoption): the record follows the boot's
 * shape with no commit, so that the host's first request for that shape only verifies, a later request for another shape is an
 * ordinary apply (a trial in {@code edges_b}, with {@code edges_a} disabled in the same transaction, and a rollback to
 * {@code edges_a}), and a boot that was told nothing leaves everything off. The overlay manager's step is
 * {@link FakePorts#frameworkBoot}; the guard of the boot-loop is {@link EdgesBootTest}'s.
 */
public final class EdgesAdoptTest {
    /** The island of the golden file on the 804 x 1748 display at 320 dpi, as the host states it at boot and as the host requests it. */
    private static final String VALUE = "1/804x1748/0,28,189,73/322,68/124/124/37";
    private static final String ISLAND = Rig.ISLAND;
    private static final String ISLAND_RIGHT = Rig.ISLAND_RIGHT;
    private static final String CORNERS = Rig.CORNERS;
    private static final String VALUE_RIGHT = "1/804x1748/3,28,189,73/322,68/124/124/37";
    private static final String A = EdgesEngine.SLOT_A;
    private static final String B = EdgesEngine.SLOT_B;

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

    private static String digest(String body) {
        return EdgesRequest.digest(Rig.canonical(body));
    }

    /** A new boot of the same device: another process, another boot token, no answer yet, the overlay manager's step made. */
    private static void boot(Rig rig, String token, String value) {
        rig.restart();
        rig.ports.boot = token;
        rig.ports.answer = "";
        rig.ports.frameworkBoot(value);
        rig.sentBodies.put(digest(ISLAND), Rig.canonical(ISLAND));
        rig.sentBodies.put(digest(ISLAND_RIGHT), Rig.canonical(ISLAND_RIGHT));
    }

    private static int transactions(Rig rig) {
        return rig.ports.count("commit") + rig.ports.count("register") + rig.ports.count("unregister");
    }

    /** The boot answer is applied, the record holds the boot's shape in edges_a, and the helper changed nothing. */
    private static void adopts() {
        Rig rig = new Rig();
        boot(rig, "boot-1", VALUE);
        same("applied:" + digest(ISLAND), rig.ports.bootResult, "the overlay manager's result");
        rig.engine.onBoot();
        same("v=1 n=boot g=- d=" + digest(ISLAND) + " s=applied", rig.ports.answer, "the boot answer names the boot's shape");
        rig.bootAnswerIsHonest("adopted");
        same(0, transactions(rig), "the helper registered, removed and committed nothing");
        same(EdgesState.Phase.ACTIVE, rig.durable.phase(), "the record says a shape is in force");
        same(A, rig.durable.goodSlot(), "in edges_a");
        same(Rig.canonical(ISLAND), rig.durable.goodBody(), "with the boot's body");
        same("boot-1", rig.durable.adoptedBoot(), "and the boot is recorded");
        same(0, rig.durable.activeCount(rig.ports.clock, "boot-1"), "the boot's budget of changes is untouched");
        // The host's first request is for the same shape: it only verifies.
        rig.send("a", ISLAND);
        same("applied", rig.state(), "the host's first request is applied");
        same(0, transactions(rig), "with no overlay change after the boot's own step");
        same(0, rig.durable.activeCount(rig.ports.clock, "boot-1"), "and no cost to the budget");
        // Spelled another way the same body is the same shape (leading zeros and the explicit anchor).
        rig.send("a", "top=c:0,028,189,073 bottom=322,68 rt=124 rb=124 pad=37");
        same("applied", rig.state(), "the same body spelled another way");
        same(0, transactions(rig), "is no change either");
        rig.invariants("adopted and asked", true);
        // The later boot broadcast says the same, and the exchange does not become a second adoption.
        rig.engine.onBootCompleted();
        check(rig.ports.answer.endsWith("s=applied"), "the later boot broadcast leaves the host's answer");
        same(0, transactions(rig), "and changes nothing");
    }

    /** The first request is for another shape: an ordinary apply, a trial in edges_b with edges_a disabled in the same transaction. */
    private static void anotherShape() {
        Rig rig = new Rig();
        boot(rig, "boot-1", VALUE);
        rig.engine.onBoot();
        rig.send("a", ISLAND_RIGHT);
        same("applied", rig.state(), "another shape is applied");
        same(B, rig.durable.goodSlot(), "in the slot that was not in force");
        same(Rig.canonical(ISLAND_RIGHT), rig.durable.goodBody(), "with its body");
        check(rig.ports.slots().enabled(B) && !rig.ports.slots().enabled(A), "edges_b is enabled and edges_a is not");
        same(1, rig.ports.count("commit"), "in one commit");
        same("commit +edges_b -edges_a", rig.ports.log.get(rig.ports.log.lastIndexOf("commit +edges_b -edges_a")), "that enables edges_b and disables edges_a");
        // Nothing brings the boot's value back within the boot: the helper's own process restarting is not a boot.
        rig.restart();
        rig.ports.answer = "";
        rig.engine.onBoot();
        same(B, rig.durable.goodSlot(), "a restart of the helper in the same boot keeps what a request put in force");
        same(Rig.canonical(ISLAND_RIGHT), rig.durable.goodBody(), "and its body");
        same("v=1 n=boot g=- d=" + digest(ISLAND_RIGHT) + " s=applied", rig.ports.answer, "and answers it");
        rig.bootAnswerIsHonest("restarted");
        // Off disables both.
        rig.ports.clock += 6000;
        same("off", rig.apply("off"), "off");
        check(!rig.ports.slots().enabled(A) && !rig.ports.slots().enabled(B), "disables both slots");
        rig.invariants("another shape", true);
    }

    /** A trial in edges_b that fails is rolled back to edges_a, with the boot's body in the record. */
    private static void rollsBackToTheBootShape() {
        Rig rig = new Rig();
        boot(rig, "boot-1", VALUE);
        rig.engine.onBoot();
        rig.ports.forcedMismatch = "the display shows something else";
        rig.send("a", ISLAND_RIGHT);
        rig.ports.forcedMismatch = null;
        same("error:verify", rig.state(), "a shape the display does not show fails");
        rig.mayBeQuarantined.add(Rig.canonical(ISLAND_RIGHT));
        check(rig.ports.slots().enabled(A) && !rig.ports.slots().enabled(B), "the boot's slot is back and the trial's is off");
        same(A, rig.durable.goodSlot(), "edges_a is in force again");
        same(Rig.canonical(ISLAND), rig.durable.goodBody(), "with the boot's body");
        check(rig.quarantined(ISLAND_RIGHT), "the failed body is quarantined");
        check(!rig.quarantined(ISLAND), "and the boot's is not");
        rig.ports.clock += 6000;
        int before = transactions(rig);
        rig.send("a", ISLAND);
        same("applied", rig.state(), "the boot's shape is still applied");
        same(before, transactions(rig), "and verifying it changes nothing");
        rig.invariants("rolled back", true);
    }

    /** A boot that was told nothing, or told something that was refused, leaves both slots off and the record off. */
    private static void noneAndInvalid() {
        for (String value : new String[] {"", "garbage", "1/780x1688/-/-/0/0/0", "1/804x1748/0,28,189,73/322,68/124/124/37/", "x"}) {
            Rig rig = new Rig();
            // A shape that a run of an earlier boot left in force, in the slot that is not the boot's.
            rig.apply(ISLAND);
            rig.ports.clock += 6000;
            rig.apply(ISLAND_RIGHT);
            same(B, rig.durable.goodSlot(), "an earlier run left edges_b in force");
            int commits = rig.ports.count("commit");
            boot(rig, "boot-2", value);
            String state = rig.ports.bootResult;
            check(state.equals("none") || state.startsWith("invalid:"), "the result of <" + value + "> is " + state);
            rig.engine.onBoot();
            same("v=1 n=boot g=- d=off s=off", rig.ports.answer, "<" + value + "> leaves the boot answering off");
            same(commits, rig.ports.count("commit"), "and the helper commits nothing for <" + value + ">");
            same(EdgesState.Phase.OFF, rig.durable.phase(), "the record is off for <" + value + ">");
            same(null, rig.durable.goodSlot(), "with no slot in force");
            check(!rig.ports.slots().enabled(A) && !rig.ports.slots().enabled(B), "both slots are off");
            same("boot-2", rig.durable.adoptedBoot(), "the boot is recorded for <" + value + ">");
            // The host's first request for a shape is an ordinary apply, which the boot's step did not count.
            rig.ports.clock += 6000;
            rig.send("a", ISLAND);
            same("applied", rig.state(), "an apply after <" + value + ">");
            rig.invariants("none or invalid", true);
        }
    }

    /** A trial that a stop cut short: its body is quarantined as it would be, unless it is the boot's own shape. */
    private static void cutShortTrial() {
        for (boolean own : new boolean[] {false, true}) {
            Rig rig = new Rig();
            rig.apply(ISLAND);
            String trialBody = Rig.canonical(own ? ISLAND : ISLAND_RIGHT);
            // The state a stop leaves: a trial recorded and enabled in edges_b, a is the shape that was in force.
            check(rig.durable.tx().phase(EdgesState.Phase.VERIFYING)
                    .trial(new EdgesState.Trial(B, trialBody, "0000000a", A, Rig.canonical(ISLAND), EdgesState.Outcome.NONE)).commit(),
                    "the trial is recorded");
            boot(rig, "boot-2", VALUE);
            rig.engine.onBoot();
            same(EdgesState.Phase.ACTIVE, rig.durable.phase(), "the record is settled by the boot's shape (own " + own + ")");
            same(A, rig.durable.goodSlot(), "in edges_a (own " + own + ")");
            same(null, rig.durable.trial() == null ? null : "trial", "the trial is cleared (own " + own + ")");
            same(!own, rig.quarantined(trialBody), "the quarantine of the cut-short trial (own " + own + ")");
            if (!own) {
                rig.mayBeQuarantined.add(trialBody);
            }
            rig.ports.clock += 6000;
            int before = transactions(rig);
            rig.send("a", own ? ISLAND : ISLAND_RIGHT);
            same(own ? "applied" : "refused:quarantined", rig.state(), "the request for the trial's body (own " + own + ")");
            same(before, transactions(rig), "and it changes nothing (own " + own + ")");
            rig.quarantinesAreEarned("cut short", ISLAND, ISLAND_RIGHT);
            rig.invariants("cut short", true);
        }
    }

    /** Owed work that a boot's step supersedes: a rollback or an off that the record owed is not done over the boot's shape. */
    private static void owedWork() {
        for (EdgesState.Phase owed : new EdgesState.Phase[] {EdgesState.Phase.NEEDS_ROLLBACK, EdgesState.Phase.NEEDS_OFF,
                EdgesState.Phase.DISABLING_OFF, EdgesState.Phase.CLEANING_STRAY, EdgesState.Phase.ROLLING_BACK}) {
            for (String value : new String[] {VALUE, ""}) {
                Rig rig = new Rig();
                rig.apply(ISLAND);
                EdgesState.Tx tx = rig.durable.tx().phase(owed);
                if (owed == EdgesState.Phase.NEEDS_ROLLBACK || owed == EdgesState.Phase.ROLLING_BACK) {
                    tx.trial(new EdgesState.Trial(B, Rig.canonical(ISLAND_RIGHT), "0000000b", A, Rig.canonical(ISLAND), EdgesState.Outcome.FAILED));
                }
                check(tx.commit(), "an owed " + owed);
                boot(rig, "boot-2", value);
                int before = transactions(rig);
                rig.engine.onBoot();
                same(before, transactions(rig), "an owed " + owed + " is not worked off over the boot's step (" + (value.isEmpty() ? "none" : "value") + ")");
                same(value.isEmpty() ? EdgesState.Phase.OFF : EdgesState.Phase.ACTIVE, rig.durable.phase(), "the boot's step settles " + owed);
                same(value.isEmpty() ? null : A, rig.durable.goodSlot(), "the slot in force after " + owed);
                same(null, rig.durable.fallbackSlot(), "no fallback after " + owed);
                same(null, rig.durable.trial() == null ? null : "trial", "no trial after " + owed);
                rig.invariants("owed", true);
            }
        }
    }

    /** What is not taken over: no result, a result that the slots or the value contradict, a record that cannot be read. */
    private static void notAdopted() {
        // An overlay manager with no such step (an older image): nothing is told, and the record follows the slots as before.
        Rig older = new Rig();
        older.apply(ISLAND);
        older.restart();
        older.ports.boot = "boot-2";
        older.ports.answer = "";
        older.engine.onBoot();
        same(null, older.durable.adoptedBoot(), "no result, no adoption");
        same("v=1 n=boot g=- d=" + digest(ISLAND) + " s=applied", older.ports.answer, "an older image answers as it did");
        same(Rig.canonical(ISLAND), older.durable.goodBody(), "and keeps what a run left");
        // The result says applied and edges_a is not enabled (the overlay manager failed after it said so).
        Rig failed = new Rig();
        failed.restart();
        failed.ports.boot = "boot-1";
        failed.ports.bootValue = VALUE;
        failed.ports.bootResult = "applied:" + digest(ISLAND);
        failed.engine.onBoot();
        same("v=1 n=boot g=- d=off s=off", failed.ports.answer, "a result the slots contradict is not claimed");
        same(EdgesState.Phase.OFF, failed.durable.phase(), "the record stays off");
        same("boot-1", failed.durable.adoptedBoot(), "and the boot is recorded, so that a later settling does not adopt");
        // The digest is not the value's.
        Rig other = new Rig();
        boot(other, "boot-1", VALUE);
        other.ports.bootResult = "applied:00000000";
        other.engine.onBoot();
        same(null, other.durable.goodBody(), "a digest that is not the value's is not adopted");
        // A record that cannot be read is not replaced by the boot's step: the helper turns the shape off, as before.
        Rig unreadable = new Rig();
        unreadable.apply(ISLAND);
        boot(unreadable, "boot-2", VALUE);
        unreadable.store.unreadable = true;
        unreadable.engine.onBoot();
        same("boot-2", unreadable.durable.adoptedBoot(), "a record that cannot be read adopts nothing, and the repair records the boot");
        same(null, unreadable.durable.goodBody(), "no shape is taken over from the boot");
        check(!unreadable.ports.slots().enabled(A) && !unreadable.ports.slots().enabled(B), "and the shape is turned off, as for any doubt");
    }

    /** Adoption is once per boot: a settling that comes after a run's own changes never takes the boot's shape back. */
    private static void oncePerBoot() {
        Rig rig = new Rig();
        boot(rig, "boot-1", VALUE);
        rig.engine.onBoot();
        rig.send("a", ISLAND_RIGHT);
        same("applied", rig.state(), "a request changes the shape");
        // The helper's process dies and its replacement settles: the overlay manager's result of the boot still says applied.
        for (int i = 0; i < 3; i++) {
            rig.restart();
            rig.engine.run();
            rig.engine.wake();
            rig.engine.onBootCompleted();
        }
        same(B, rig.durable.goodSlot(), "the replacement keeps what the request put in force");
        same(Rig.canonical(ISLAND_RIGHT), rig.durable.goodBody(), "with its body");
        // The shape is rolled back in this boot to edges_a (which holds the boot's shape still), and the process is replaced again.
        rig.ports.clock += 6000;
        rig.ports.forcedMismatch = "x";
        rig.send("a", CORNERS);
        rig.ports.forcedMismatch = null;
        rig.mayBeQuarantined.add(Rig.canonical(CORNERS));
        same("error:verify", rig.state(), "a failed trial");
        same(B, rig.durable.goodSlot(), "rolls back to what was in force");
        rig.restart();
        rig.engine.onBootCompleted();
        same(B, rig.durable.goodSlot(), "and a replacement does not take the boot's shape again");
        // The next boot adopts the next boot's shape, which is another value.
        boot(rig, "boot-2", VALUE_RIGHT);
        rig.engine.onBoot();
        same(A, rig.durable.goodSlot(), "the next boot takes its own shape");
        same(Rig.canonical(ISLAND_RIGHT), rig.durable.goodBody(), "with its body");
        same("boot-2", rig.durable.adoptedBoot(), "and records it");
        rig.invariants("once per boot", true);
    }

    /** What the state file carries is readable by the helper of the release before: the key is the only addition. */
    private static void stateKeys() {
        Rig rig = new Rig();
        boot(rig, "boot-1", VALUE);
        rig.engine.onBoot();
        java.util.Set<String> keys = new java.util.TreeSet<>(rig.store.disk.keySet());
        check(keys.contains("adopted.boot"), "the key of the boot adopted is written");
        Rig earlier = new Rig();
        earlier.apply(ISLAND);
        java.util.Set<String> before = new java.util.TreeSet<>(earlier.store.disk.keySet());
        keys.removeAll(before);
        check(keys.isEmpty() || keys.equals(new java.util.TreeSet<>(java.util.Arrays.asList("adopted.boot"))),
                "a record of the shape adds no key but the boot's: " + keys);
    }


    /** The helper's and the framework's first boots of a shape: the boot's step, then the first boot broadcast. */
    private static void bootAndAnswer(Rig rig, String token, String value) {
        boot(rig, token, value);
        rig.engine.onBoot();
    }

    /**
     * A shape that the framework applied at boot, that the helper took over and that the display shows, is verified by the first
     * request for it, whatever the quarantine says of the trials of its body that earlier boots cut short or failed: the
     * quarantine is about putting a shape in force, which the boot did, and not about one that is shown.
     */
    private static void quarantinedBootShape() {
        for (int variant = 0; variant < 2; variant++) {
            String how = variant == 0 ? "failed verifications" : "interrupted trials";
            Rig rig = new Rig();
            for (int n = 0; n < 2; n++) {
                bootAndAnswer(rig, "trial-" + n, "");
                if (variant == 0) {
                    rig.ports.forcedMismatch = "display mismatch";
                    same("error:verify", rig.apply(ISLAND), "a failed trial (" + how + ")");
                    rig.ports.forcedMismatch = null;
                } else {
                    rig.killer().killOn = "store VERIFYING";
                    check(rig.sendKilled("a", ISLAND), "the process is stopped in the trial (" + how + ")");
                    bootAndAnswer(rig, "stopped-" + n, "");
                    rig.engine.run();
                }
                rig.later(6000);
            }
            rig.mayBeQuarantined.add(Rig.canonical(ISLAND));
            check(rig.quarantined(ISLAND), "the shape is quarantined after two of them (" + how + ")");
            bootAndAnswer(rig, "framework", VALUE);
            same("v=1 n=boot g=- d=" + digest(ISLAND) + " s=applied", rig.ports.answer, "the boot answer (" + how + ")");
            rig.ports.clock += 6000;
            int before = transactions(rig);
            rig.send("a", ISLAND);
            same("applied", rig.state(), "the first request for the shape in force verifies it (" + how + ")");
            rig.send("c", ISLAND);
            same("applied", rig.state(), "and a check says it is in force (" + how + ")");
            same(before, transactions(rig), "and nothing is changed (" + how + ")");
            // Not in force, it is refused as before.
            rig.later(6000);
            same("applied", rig.apply(CORNERS), "another shape goes in (" + how + ")");
            rig.later(6000);
            same("refused:quarantined", rig.apply(ISLAND), "the quarantined shape is refused when it is not in force (" + how + ")");
            rig.quarantinesAreEarned("quarantined boot shape", ISLAND);
            rig.invariants("quarantined boot shape", true);
        }
    }

    /**
     * The write that takes the boot's step over fails. The record is then the one the boot found: a stop in a trial of the very
     * shape the boot applied must not be settled against it (the trial rolled back would turn the boot's shape off and
     * quarantine it), and no request is served from it. The helper asks to be woken, and the boot's second broadcast or the wake
     * does it once the storage writes again.
     */
    private static void failedAdoptionWrite() {
        for (int entry = 0; entry < 3; entry++) {
            Rig rig = new Rig();
            rig.killer().killOn = "store VERIFYING";
            check(rig.sendKilled("a", ISLAND), "stopped while the trial is verified");
            boot(rig, "two", VALUE);
            // the adoption is the next write; the request the key still holds must not be served while it is not made
            rig.store.failFromCommit = rig.store.commits + 1;
            int before = transactions(rig);
            rig.engine.onBoot();
            same(EdgesState.Phase.VERIFYING, rig.durable.phase(), "the record is the one the stop left");
            same(1, rig.enabledCount(), "the boot's shape stays enabled");
            same(false, rig.quarantined(ISLAND), "nothing is quarantined");
            same(before, transactions(rig), "and nothing is changed in the overlay manager");
            same("", rig.ports.answer, "no boot answer is written from a record the helper could not take over");
            rig.engine.run();
            same(before, transactions(rig), "no request is served over it");
            check(rig.engine.retryDelayMillis() > 0, "a wake is asked for");
            rig.store.failFromCommit = 0;
            rig.later(EdgesEngine.RETRY_MILLIS);
            if (entry == 0) {
                rig.engine.wake();
            } else if (entry == 1) {
                rig.engine.onBootCompleted();
            } else {
                rig.engine.run();
                rig.engine.onBootCompleted();
            }
            same(EdgesState.Phase.ACTIVE, rig.durable.phase(), "the retry takes the boot's step over (" + entry + ")");
            same(A, rig.durable.goodSlot(), "in edges_a (" + entry + ")");
            same(Rig.canonical(ISLAND), rig.durable.goodBody(), "with the boot's body (" + entry + ")");
            same(null, rig.durable.trial() == null ? null : "trial", "the trial is cleared (" + entry + ")");
            same(false, rig.quarantined(ISLAND), "the shape is not quarantined (" + entry + ")");
            same(1, rig.enabledCount(), "and is enabled (" + entry + ")");
            same(before, transactions(rig), "with no change of the overlay manager (" + entry + ")");
            same("v=1 n=boot g=- d=" + digest(ISLAND) + " s=applied", rig.ports.answer, "and the boot is answered (" + entry + ")");
            check(rig.engine.retryDelayMillis() < 0, "nothing is owed (" + entry + ")");
            rig.invariants("failed adoption write", true);
        }
        // A failure of the write of a boot that adopts nothing (the record is the boot's and settled) holds the boot's work as well.
        Rig rig = new Rig();
        rig.apply(CORNERS);
        boot(rig, "two", "");
        rig.store.failFromCommit = rig.store.commits + 1;
        rig.engine.onBoot();
        same(null, rig.durable.adoptedBoot(), "the boot is not recorded");
        rig.store.failFromCommit = 0;
        check(rig.engine.retryDelayMillis() > 0, "and a wake is asked for, though the record is settled");
        rig.later(EdgesEngine.RETRY_MILLIS);
        rig.engine.wake();
        same("two", rig.durable.adoptedBoot(), "the retry records it");
        same(EdgesState.Phase.OFF, rig.durable.phase(), "and the record is off");
        same("v=1 n=boot g=- d=off s=off", rig.ports.answer, "answered");
    }

    /**
     * What the host asked for when the machine stopped is not taken again by the next boot: the key holds the request, the
     * boot receiver reads it, and a request that the stop cut short (a shape registered and not recorded, an off whose phase was
     * written) would be done over what the new boot's step put in force. The request is on record from before its first effect and
     * is retired at the boot's takeover; a request that no process took, or one written after, is served.
     */
    private static void replayAfterAStop() {
        // a shape cut short before its trial was recorded, then a boot with no value
        Rig rig = new Rig();
        rig.killer().killOn = "register edges_a";
        check(rig.sendKilled("a", ISLAND), "stopped after the shape was registered");
        bootAndAnswer(rig, "unshaped", "");
        same("v=1 n=boot g=- d=off s=off", rig.ports.answer, "the boot with no value answers off");
        rig.engine.run();
        same(0, rig.enabledCount(), "the request that was cut short is not taken again");
        same("v=1 n=boot g=- d=off s=off", rig.ports.answer, "and the boot answer stays");
        rig.later(6000);
        same("applied", rig.apply(CORNERS), "a new request is served");
        rig.invariants("replay of a shape", true);
        // an off cut short in its phase, then a boot with a value
        Rig off = new Rig();
        same("applied", off.apply(CORNERS), "a shape in force");
        off.later(6000);
        off.killer().killOn = "store DISABLING_OFF";
        check(off.sendKilled("a", "off"), "stopped in the off");
        bootAndAnswer(off, "two", VALUE);
        off.engine.run();
        same(1, off.enabledCount(), "the off that was cut short does not turn the boot's shape off");
        same("v=1 n=boot g=- d=" + digest(ISLAND) + " s=applied", off.ports.answer, "and the answer is the boot's");
        off.later(6000);
        same("off", off.apply("off"), "a new off is served");
        off.invariants("replay of an off", true);
        // a request that no process took: written for the new boot, it is served
        Rig fresh = new Rig();
        bootAndAnswer(fresh, "next", VALUE);
        fresh.ports.request = "v=1 n=0000ffff g=9 m=a " + CORNERS;
        fresh.later(6000);
        fresh.engine.run();
        same("applied", fresh.state(), "a request that no process took is served");
        same(Rig.canonical(CORNERS), fresh.durable.goodBody(), "and is in force");
        // the request is on record before its first effect: a stop at the first one leaves it
        Rig first = new Rig();
        Killer killer = first.killer();
        killer.killOn = "store -";
        check(first.sendKilled("a", ISLAND), "stopped at the first write of the record");
        check(killer.trace.get(killer.trace.size() - 1).equals("store -"), "the write that records the request: " + killer.trace);
        check(killer.trace.stream().noneMatch(effect -> effect.startsWith("register") || effect.startsWith("unregister")
                || effect.startsWith("commit")), "before any change of the overlay manager: " + killer.trace);
        bootAndAnswer(first, "next", VALUE);
        first.engine.run();
        same(1, first.enabledCount(), "its request is retired at the boot's takeover");
        // a stop in the same boot does not retire it: the restarted process answers the request
        Rig same = new Rig();
        same.killer().killOn = "register edges_a";
        check(same.sendKilled("a", ISLAND), "stopped after the shape was registered");
        same.restart();
        same.engine.run();
        check(same.ports.answer.endsWith("s=applied"), "the same boot's restart answers the request: " + same.ports.answer);
    }

    /**
     * A record that could not be read is repaired, and the boot is recorded in the repair: a later settling of the same boot
     * (the helper's process restarted) does not take over the boot's shape over what a request put in force after the repair.
     */
    private static void repairedRecordIsNotAdoptedLate() {
        Rig rig = new Rig();
        boot(rig, "boot-1", VALUE);
        rig.store.unreadable = true;
        rig.engine.onBoot();
        same("boot-1", rig.durable.adoptedBoot(), "the repair records the boot");
        rig.ports.clock += 6000;
        same("applied", rig.apply(ISLAND_RIGHT), "another shape is put in force after the repair");
        rig.restart();
        rig.engine.onBootCompleted();
        same(Rig.canonical(ISLAND_RIGHT), rig.durable.goodBody(), "a restart in the same boot keeps what the request put in force");
        rig.ports.clock += 6000;
        rig.send("c", ISLAND_RIGHT);
        same("applied", rig.state(), "and a check of it says it is in force");
        rig.invariants("repaired record", true);
    }

    /**
     * The request is on record before anything is said or done for it, `pending` included. A stop between the two used to leave no
     * record of a request the host was told was taken, and the next boot, which was told nothing, then read the request from the
     * key and put its shape in force over the boot's. A record that cannot be written stops the request there: nothing is
     * answered or done, and the wake takes the request again.
     */
    private static void requestRecordedFirst() {
        Rig rig = new Rig();
        Killer killer = rig.killer();
        killer.killOn = "answer";
        check(rig.sendKilled("a", ISLAND), "stopped at the answer `pending`");
        check(killer.trace.get(killer.trace.size() - 2).equals("store -"), "the request is on record before its `pending`: " + killer.trace);
        check(killer.trace.stream().noneMatch(effect -> effect.startsWith("register") || effect.startsWith("commit")),
                "and before any change of the overlay manager: " + killer.trace);
        bootAndAnswer(rig, "next", "");
        same("v=1 n=boot g=- d=off s=off", rig.ports.answer, "the boot with no value answers off");
        rig.engine.run();
        same(0, rig.enabledCount(), "the request that was cut short at its `pending` is not taken again");
        rig.later(6000);
        same("applied", rig.apply(CORNERS), "a new request is served");
        rig.invariants("a stop at pending", true);
        // a record that cannot be written: nothing is said or done, and the wake takes the request again
        Rig failing = new Rig();
        failing.store.failFromCommit = failing.store.commits + 1;
        int before = transactions(failing);
        failing.send("a", ISLAND);
        same("", failing.ports.answer, "a request that cannot be put on record is not answered `pending`");
        same(before, transactions(failing), "and nothing is done for it");
        check(failing.engine.retryDelayMillis() > 0, "a wake is asked for");
        failing.store.failFromCommit = 0;
        failing.later(EdgesEngine.RETRY_MILLIS);
        failing.engine.wake();
        same("applied", failing.state(), "the wake takes the request once the record can be written");
        check(failing.engine.retryDelayMillis() < 0, "nothing is owed after it");
        failing.invariants("a request that could not be recorded", true);
    }

    /** The record an older helper left: no request on record. */
    private static void legacy(Rig rig) {
        for (String key : new String[] {"inprogress.id", "inprogress.boot", "adopted.boot"}) {
            rig.store.disk.remove(key);
            rig.store.cache.remove(key);
        }
    }

    /**
     * An older helper cut short in an operation (its record names no request but a trial's) leaves the request in the key. The
     * boot that follows with the host's shape in force must not do it again over that shape: the boot broadcast finds the key
     * holding it, and the takeover gives it up. A request of another kind, one that a later entry point finds, and one the helper
     * answered are not it.
     */
    private static void requestAnOlderHelperLeft() {
        // an off cut short in its phase
        Rig off = new Rig();
        same("applied", off.apply(CORNERS), "a shape in force");
        off.later(6000);
        off.killer().killOn = "store DISABLING_OFF";
        check(off.sendKilled("a", "off"), "an older helper stopped in the off");
        legacy(off);
        same(null, off.durable.inProgressId(), "the record names no request");
        bootAndAnswer(off, "two", VALUE);
        off.engine.run();
        same(1, off.enabledCount(), "the off that was cut short does not turn the boot's shape off");
        same("v=1 n=boot g=- d=" + digest(ISLAND) + " s=applied", off.ports.answer, "and the answer is the boot's");
        off.later(6000);
        same("off", off.apply("off"), "a new off is served");
        off.invariants("an older helper's off", true);
        // a trial that was verified: its id is on the record
        Rig trial = new Rig();
        trial.killer().killOn = "store VERIFYING";
        check(trial.sendKilled("a", CORNERS), "an older helper stopped in a trial");
        legacy(trial);
        bootAndAnswer(trial, "two", VALUE);
        trial.engine.run();
        same(Rig.canonical(ISLAND), trial.durable.goodBody(), "the trial that was cut short does not replace the boot's shape");
        same(1, trial.enabledCount(), "and the boot's shape is enabled");
        trial.invariants("an older helper's trial", true);
        // an apply that the key holds while the record is of an off is not the off: it is served
        Rig other = new Rig();
        same("applied", other.apply(CORNERS), "a shape in force");
        other.later(6000);
        other.killer().killOn = "store DISABLING_OFF";
        check(other.sendKilled("a", "off"), "an older helper stopped in the off");
        legacy(other);
        other.ports.request = "v=1 n=0000ffff g=9 m=a " + CORNERS;
        other.sentBodies.put(digest(CORNERS), Rig.canonical(CORNERS));
        bootAndAnswer(other, "two", VALUE);
        other.later(6000);
        other.engine.run();
        same(Rig.canonical(CORNERS), other.durable.goodBody(), "a request of another kind is served");
        // a request that the host writes after the boot broadcast is served, whatever its kind
        Rig later = new Rig();
        same("applied", later.apply(CORNERS), "a shape in force");
        later.later(6000);
        later.killer().killOn = "store DISABLING_OFF";
        check(later.sendKilled("a", "off"), "an older helper stopped in the off");
        legacy(later);
        bootAndAnswer(later, "two", VALUE);
        later.later(6000);
        same("off", later.apply("off"), "an off written for this boot after the broadcast is served");
        later.invariants("a request after the broadcast", true);
        // an entry point that is not the boot broadcast cannot tell the key's request from one written for this boot: it is served
        Rig first = new Rig();
        same("applied", first.apply(CORNERS), "a shape in force");
        first.later(6000);
        first.killer().killOn = "store DISABLING_OFF";
        check(first.sendKilled("a", "off"), "an older helper stopped in the off");
        legacy(first);
        boot(first, "two", VALUE);
        first.later(6000);
        first.engine.run();
        same(0, first.enabledCount(), "a first call that is not the boot broadcast serves what the key holds");
    }

    /**
     * A record that cannot be read is repaired before anything is settled or served: the repair is the write that records the
     * boot, and a request served over an unrepaired record would be taken over by the boot's step at the next start of the process.
     */
    private static void doubtRepairRequired() {
        Rig rig = new Rig();
        boot(rig, "boot-1", VALUE);
        rig.store.unreadable = true;
        rig.store.failFromCommit = rig.store.commits + 1;
        rig.engine.onBoot();
        same("", rig.ports.answer, "the boot is not answered while the record is not repaired");
        rig.ports.request = "v=1 n=0000ffff g=9 m=a " + ISLAND_RIGHT;
        rig.sentBodies.put(digest(ISLAND_RIGHT), Rig.canonical(ISLAND_RIGHT));
        int before = transactions(rig);
        rig.later(6000);
        rig.engine.run();
        same(before, transactions(rig), "no request is served over a record that was not repaired");
        same(null, rig.durable.adoptedBoot(), "the boot is not recorded");
        check(rig.engine.retryDelayMillis() > 0, "a wake is asked for");
        rig.store.failFromCommit = 0;
        rig.later(EdgesEngine.RETRY_MILLIS);
        rig.engine.wake();
        same("boot-1", rig.durable.adoptedBoot(), "the retry repairs the record and records the boot");
        same(Rig.canonical(ISLAND_RIGHT), rig.durable.goodBody(), "and the request is served");
        rig.restart();
        rig.engine.onBootCompleted();
        same(Rig.canonical(ISLAND_RIGHT), rig.durable.goodBody(), "a restart in the same boot keeps what the request put in force");
        rig.invariants("a repair that failed", true);
    }

    /**
     * The takeover that could not be written at either broadcast is written by the job's run, after the last broadcast: the boot is
     * answered then, since no later one comes to do it and nothing is owed any more to wake for.
     */
    private static void lateAdoptionAnswers() {
        Rig rig = new Rig();
        boot(rig, "boot-1", VALUE);
        rig.store.failFromCommit = rig.store.commits + 1;
        rig.engine.onBoot();
        rig.engine.onBootCompleted();
        same("", rig.ports.answer, "no boot answer from a record that could not be taken over");
        rig.store.failFromCommit = 0;
        rig.engine.run();
        same("v=1 n=boot g=- d=" + digest(ISLAND) + " s=applied", rig.ports.answer, "the run that takes the boot over answers it");
        check(rig.engine.retryDelayMillis() < 0, "nothing is owed");
        rig.invariants("a late adoption", true);
    }

    public static void main(String[] args) {
        adopts();
        anotherShape();
        rollsBackToTheBootShape();
        noneAndInvalid();
        cutShortTrial();
        owedWork();
        notAdopted();
        oncePerBoot();
        stateKeys();
        quarantinedBootShape();
        failedAdoptionWrite();
        replayAfterAStop();
        repairedRecordIsNotAdoptedLate();
        requestRecordedFirst();
        requestAnOlderHelperLeft();
        doubtRepairRequired();
        lateAdoptionAnswers();
        System.out.println("checks: " + checks);
        System.out.println("PASS");
    }
}
