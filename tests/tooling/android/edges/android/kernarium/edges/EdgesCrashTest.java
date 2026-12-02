// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.util.ArrayList;
import java.util.List;
import java.util.function.Consumer;

/**
 * The helper killed after every effect of every operation, then restarted: for each number of earlier changes and each
 * operation, the process is stopped after the first effect (a write of the answer property, a registration, a removal, a
 * commit to the overlay manager or a write to the store), then after the second, and so on to the last; the new process
 * reconciles, takes the request again and, when the ledger held something back, is woken at the moment it allows. After
 * each, the invariants of {@link Rig} hold: no more than twelve visible changes in ten minutes, no new shape inside the
 * spacing, a ledger that covers the display's changes, one final answer per request, no slot enabled that is not in
 * force, nothing left owed, no body quarantined that did not earn it, and after an off no shape comes back.
 *
 * <p>Each kill is also made one that the scheduler does not answer: nothing starts the next process but the wake that the run
 * armed before it took anything, at the time it asked for. That process takes the request the key still holds to its final
 * answer, with no notification, and the invariants hold after it all the same.
 *
 * <p>Each kill is also made the stop of the whole machine: the next start is a new boot, and the overlays that were
 * listed have lost their files, the first, the second or both (the writeback did not happen before the stop), or hold
 * the files of their earlier registration. The boot's answer is then never "applied" for a body whose shape the display
 * does not show.
 */
public final class EdgesCrashTest {
    private static int checks;
    private static int crashPoints;

    private static void check(boolean condition, String what) {
        checks++;
        if (!condition) {
            throw new AssertionError(what);
        }
    }

    /** One operation: how the device is prepared, and what the request is. */
    private static final class Op {
        final String name;
        final Consumer<Rig> setup;
        final Consumer<Rig> run;
        /** Whether a trial is made, so that a kill in it can quarantine the body. */
        final String body;
        final boolean off;

        Op(String name, Consumer<Rig> setup, Consumer<Rig> run, String body, boolean off) {
            this.name = name;
            this.setup = setup;
            this.run = run;
            this.body = body;
            this.off = off;
        }
    }

    private static String body(int i) {
        return "top=" + (i % 60) + ",28,189,73 bottom=322,68 rt=" + (100 + i / 60) + " rb=124 pad=37";
    }

    private static final String NEW = body(40);
    private static final EdgesShape.Display PARITY = new EdgesShape.Display(805, 1748, 320);

    private static void applyMany(Rig rig, int n) {
        for (int i = 0; i < n; i++) {
            check(rig.apply(body(i)).equals("applied"), "setup change " + (i + 1) + ": " + rig.state());
            rig.later(6000);
        }
    }

    /** A failed trial whose rollback the overlay manager refused: the candidate is enabled and the rollback owed. */
    private static void owedRollback(Rig rig, int prior) {
        applyMany(rig, prior);
        rig.ports.forcedMismatch = "no";
        rig.ports.failCommitNumber = rig.ports.count("commit") + 2;
        rig.apply(body(41));
        rig.mayBeQuarantined.add(Rig.canonical(body(41)));
        rig.ports.forcedMismatch = null;
        rig.ports.failCommitNumber = 0;
        rig.later(6000);
    }

    /** A second slot, registered and enabled from outside with the shape of the one in force. */
    private static void bothEnabled(Rig rig, int prior) {
        applyMany(rig, Math.max(prior, 1));
        String good = rig.ports.enabledSlot();
        String other = good.equals(EdgesEngine.SLOT_A) ? EdgesEngine.SLOT_B : EdgesEngine.SLOT_A;
        rig.ports.outsideRegister(other, rig.ports.slots.get(good).shape, true);
        rig.outsideTouched = true;
    }

    private static List<Op> operations(int prior) {
        List<Op> ops = new ArrayList<>();
        ops.add(new Op("apply-new", rig -> applyMany(rig, prior), rig -> rig.send("a", NEW), NEW, false));
        ops.add(new Op("apply-fail-verify", rig -> applyMany(rig, prior), rig -> {
            rig.ports.forcedMismatch = "no";
            rig.send("a", NEW);
        }, NEW, false));
        ops.add(new Op("apply-inconclusive", rig -> applyMany(rig, prior), rig -> {
            rig.ports.perturb = observed -> observed.padding += 9;
            rig.ports.onPoll = () -> rig.ports.display = PARITY;
            rig.send("a", NEW);
        }, NEW, false));
        if (prior > 0) {
            ops.add(new Op("apply-dup", rig -> applyMany(rig, prior), rig -> rig.send("a", body(prior - 1)), null, false));
        }
        ops.add(new Op("off", rig -> applyMany(rig, prior), rig -> rig.send("a", "off"), null, true));
        ops.add(new Op("off-after-failed-rollback", rig -> owedRollback(rig, prior), rig -> rig.send("a", "off"), null, true));
        ops.add(new Op("apply-after-failed-rollback", rig -> owedRollback(rig, prior), rig -> rig.send("a", NEW), NEW, false));
        ops.add(new Op("off-both-enabled", rig -> bothEnabled(rig, prior), rig -> rig.send("a", "off"), null, true));
        ops.add(new Op("apply-both-enabled", rig -> bothEnabled(rig, prior), rig -> rig.send("a", NEW), NEW, false));
        ops.add(new Op("check", rig -> applyMany(rig, prior), rig -> rig.send("c", body(Math.max(prior, 1) - 1)), null, false));
        // A check only reads: what is owed is not settled by it (I6).
        ops.add(new Op("check-while-owed", rig -> owedRollback(rig, prior), rig -> rig.send("c", body(Math.max(prior, 1) - 1)), null, false));
        return ops;
    }

    /**
     * The process was killed and the scheduler starts nothing: the wake that the run armed is due at the time it asked for, the
     * next process is started by it alone, and the request that the key holds has its final answer when it has run, with no
     * wake left armed, whatever step the first process died at.
     */
    private static void recoveredByTheWake(Rig rig, String when) {
        long armed = rig.ports.recoveryAt;
        String line = rig.ports.request;
        String id = line.substring(line.indexOf("n=") + 2, line.indexOf(" g="));
        if (armed < 0) {
            // The process died after its last effect, the wake taken back: the run had ended, and the answer is final.
            check(rig.ports.answer.contains("n=" + id + " ") && !rig.ports.answer.endsWith("s=pending"),
                    when + ": a run that took its wake back has answered: " + rig.ports.answer);
            // Whatever it left owed is for the next start, as after any kill.
            rig.restart();
            rig.ports.clock += 1000;
            rig.engine.reconcile();
            return;
        }
        check(armed == rig.ports.recoveryArmedAt + EdgesEngine.RECOVERY_MILLIS,
                when + ": the wake is due after the stated time, from when the run began");
        rig.restart();
        rig.ports.clock = Math.max(rig.ports.clock, armed);
        rig.engine.wake();
        String answer = rig.ports.answer;
        check(answer.contains("n=" + id + " ") && !answer.endsWith("s=pending") && !answer.isEmpty(),
                when + ": the request has its final answer after the wake: " + answer);
        check(rig.ports.recoveryAt == -1, when + ": the wake that ran has taken its own back");
    }

    /** How many effects the operation has when nothing kills it. */
    private static int effects(Op op) {
        Rig rig = new Rig();
        op.setup.accept(rig);
        Killer counter = rig.killer();
        op.run.accept(rig);
        return counter.effects;
    }

    /**
     * What the machine's stop does to the listed overlays, as {lost, stale}: nothing (the process alone), then the files
     * of each and of both lost, then each and both holding the files of their earlier registration.
     */
    private static final String[][][] STOPS = {null,
        {{EdgesEngine.SLOT_A}, {}}, {{EdgesEngine.SLOT_B}, {}}, {{EdgesEngine.SLOT_A, EdgesEngine.SLOT_B}, {}},
        {{}, {EdgesEngine.SLOT_A}}, {{}, {EdgesEngine.SLOT_B}}, {{}, {EdgesEngine.SLOT_A, EdgesEngine.SLOT_B}}};

    private static void killedAt(Op op, int prior, int point, String[][] stop, boolean viaWake) {
        String when = op.name + " after " + prior + " changes, killed after effect " + point
                + (viaWake ? ", the scheduler does not start the helper again, its wake does" : "")
                + (stop == null ? "" : ", the machine stopped, files lost: " + String.join("+", stop[0])
                        + ", files of the earlier overlay: " + String.join("+", stop[1]));
        Rig rig = new Rig();
        op.setup.accept(rig);
        Killer killer = rig.killer();
        killer.killAfter = point;
        boolean killed = false;
        try {
            op.run.accept(rig);
        } catch (FakePorts.Crash crash) {
            killed = true;
        }
        check(killed, when + ": the process was killed");
        crashPoints++;
        String killedOn = killer.killedOn;
        // What the process did and what the verifier said is not known to the next one.
        rig.ports.forcedMismatch = null;
        rig.ports.perturb = null;
        rig.ports.onPoll = null;
        rig.ports.display = new EdgesShape.Display(804, 1748, 320);
        rig.ports.failCommitNumber = 0;
        boolean verdictRecorded = false;
        for (String effect : killer.trace) {
            if (effect.startsWith("store ROLLING_BACK INCONCLUSIVE")) {
                verdictRecorded = true;
            }
        }
        if (op.body != null && !(op.name.equals("apply-inconclusive") && verdictRecorded)) {
            rig.mayBeQuarantined.add(Rig.canonical(op.body));
        }
        if (op.body != null && op.name.equals("apply-fail-verify")) {
            rig.mayBeQuarantined.add(Rig.canonical(op.body));
        }
        rig.store.killer = null;
        rig.ports.killer = null;
        int logAtKill = rig.ports.log.size();
        if (stop == null && viaWake) {
            recoveredByTheWake(rig, when);
            rig.ports.clock += 1000;
        } else if (stop == null) {
            rig.restart();
            rig.ports.clock += 1000;
            rig.engine.reconcile();
        } else {
            rig.hardStop(stop[0], stop[1]);
            rig.ports.clock += 1000;
            rig.engine.onBoot();
            rig.bootAnswerIsHonest(when + " (the boot answer)");
        }
        rig.ledgerCovers(when + " (after the restart: " + killedOn + ")");
        rig.invariants(when + " (after the restart: " + killedOn + ")", false);
        if (!rig.durable.phase().settled()) {
            check(rig.engine.retryDelayMillis() > 0, when + ": work that is owed is asked for: " + rig.describe());
            check(rig.durable.activeCount(rig.ports.clock, rig.ports.boot) + 1 > EdgesEngine.CHURN_LIMIT,
                    when + ": work is owed only while the window is full: " + rig.describe());
        }
        // The key still holds the request: a notification takes it again.
        rig.engine.run();
        rig.ledgerCovers(when + " (after the notification)");
        rig.invariants(when + " (after the notification)", false);
        // The window passes, and a wake-up does what the window held back.
        rig.ports.clock += EdgesState.CHURN_WINDOW_MILLIS + 1;
        rig.engine.wake();
        rig.invariants(when + " (after the window)", true);
        check(rig.engine.retryDelayMillis() == -1, when + ": nothing is owed after the wake-up");
        if (op.off) {
            // A rollback that was owed may put the shape that was in force back; once a commit has only disabled, nothing
            // is enabled again.
            boolean disabled = false;
            for (String entry : rig.ports.log.subList(logAtKill, rig.ports.log.size())) {
                disabled |= entry.startsWith("commit +null");
                check(!(disabled && entry.startsWith("commit +edges")), when + ": a shape came back after the off: " + entry);
            }
            String last = rig.state();
            check(last.equals("off") || last.equals("refused:busy"), when + ": the off is answered off, or busy when the window is full: " + last);
            if (last.equals("off")) {
                check(rig.ports.enabledSlot() == null, when + ": the off stands");
            }
        }
        rig.quarantinesAreEarned(when, body(prior), NEW, body(41));
        if (op.body != null && op.name.equals("apply-inconclusive") && verdictRecorded) {
            check(!rig.quarantined(op.body), when + ": a recorded inconclusive verdict never quarantines");
        }
    }

    public static void main(String[] args) {
        int[] priors = {0, 1, 2, 10, 11};
        int operations = 0;
        for (int prior : priors) {
            for (Op op : operations(prior)) {
                operations++;
                int points = effects(op);
                for (int point = 1; point <= points; point++) {
                    for (String[][] stop : STOPS) {
                        killedAt(op, prior, point, stop, false);
                    }
                    killedAt(op, prior, point, null, true);
                }
            }
        }
        System.out.println(checks + " checks, " + crashPoints + " crash points in " + operations + " operations");
        check(crashPoints >= 1500, "the matrix reaches at least 1500 crash points: " + crashPoints);
        System.out.println("PASS");
    }
}
