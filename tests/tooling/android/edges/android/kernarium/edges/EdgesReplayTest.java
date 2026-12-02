// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.util.ArrayList;
import java.util.List;

/**
 * The review findings, each as the sequence that found it, and the amendments to the design: what a delayed rollback
 * costs (R2, F2), what a kill after a disable leaves (F1), what a failed write does to an answer (F3), the verifier at
 * the end of the time (F4), one transaction for two disables (F5), a failed promotion (EXTRA1), a rollback at boot
 * (EXTRA2), an enabled slot that is never removed (EXTRA3), the cold check (A1), a failed directory sync (A2), the wake-up
 * for owed work (A3), a transaction that took effect and said it did not (A4), the outcome recorded before it is acted on
 * (A5), the quarantine key (A6). Each holds the invariants of {@link Rig} at the end.
 */
public final class EdgesReplayTest {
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

    private static final String ISLAND = Rig.ISLAND;
    private static final String ISLAND_RIGHT = Rig.ISLAND_RIGHT;
    private static final String CORNERS = Rig.CORNERS;

    /** A body that no other test body is, by its index. */
    private static String body(int i) {
        return "top=" + (i % 60) + ",28,189,73 bottom=322,68 rt=" + (100 + i / 60) + " rb=124 pad=37";
    }

    private static int visibleIn(Rig rig, long from, long to) {
        int n = 0;
        for (long time : rig.ports.visible) {
            if (time >= from && time <= to) {
                n++;
            }
        }
        return n;
    }

    /** The most visible changes of the helper in any ten minutes. */
    private static int mostVisible(Rig rig) {
        int most = 0;
        for (long end : rig.ports.visible) {
            most = Math.max(most, visibleIn(rig, end - EdgesState.CHURN_WINDOW_MILLIS + 1, end));
        }
        return most;
    }

    /** n verified changes, six seconds apart. */
    private static void applyMany(Rig rig, int n) {
        for (int i = 0; i < n; i++) {
            same("applied", rig.apply(body(i)), "verified change " + (i + 1));
            rig.later(6000);
        }
    }

    // ---- R2: a rollback that happens two minutes late is counted when it happens
    private static void r2() {
        Rig rig = new Rig();
        rig.ports.crashAfter = "commit";
        check(rig.sendKilled("a", ISLAND), "the process is killed after the enable");
        rig.ports.crashAfter = null;
        long enabled = rig.ports.clock;
        rig.restart();
        rig.later(120000);
        long recovered = rig.ports.clock;
        rig.engine.reconcile();
        check(rig.ports.enabledSlot() == null, "the restart rolls the candidate back");
        same(2, rig.durable.activeCount(recovered, rig.ports.boot), "and the window holds the enable and the rollback");
        // Past the time the enable leaves the window, the rollback is still in it: nine changes and an off, no more.
        rig.ports.clock = enabled + EdgesState.CHURN_WINDOW_MILLIS + 1;
        int done = 0;
        for (int i = 0; i < 9; i++) {
            same("applied", rig.apply(body(i)), "change " + (i + 1));
            rig.later(6000);
            done++;
        }
        same("refused:busy", rig.apply(body(9)), "the tenth is refused: the rollback still counts");
        rig.later(6000);
        same("off", rig.apply("off"), "an off fits the twelfth");
        check(mostVisible(rig) <= EdgesEngine.CHURN_LIMIT, "no ten minutes held more than twelve visible changes: " + mostVisible(rig));
        rig.invariants("R2", true);
    }

    // ---- F1: a kill after the off reached the overlay manager does not bring the previous shape back
    private static void f1() {
        Rig rig = new Rig();
        applyMany(rig, 10);
        // The eleventh fails verification and its rollback is refused once.
        rig.ports.forcedMismatch = "no";
        rig.ports.failCommitNumber = 12;
        same("error:verify", rig.applyNoting(body(10)), "the eleventh does not verify");
        rig.ports.forcedMismatch = null;
        check(rig.ports.enabledSlot() != null && rig.durable.phase() == EdgesState.Phase.NEEDS_ROLLBACK, "its rollback is owed");
        rig.later(6000);
        // The off sends its disable and the process is killed before it records anything more.
        rig.ports.crashAfter = "commit";
        check(rig.sendKilled("a", "off"), "killed after the disable");
        rig.ports.crashAfter = null;
        check(rig.ports.enabledSlot() == null, "the disable reached the overlay manager");
        int commits = rig.ports.count("commit");
        rig.restart();
        rig.engine.reconcile();
        same(commits, rig.ports.count("commit"), "the restart commits nothing: the previous shape is not enabled again");
        check(rig.ports.enabledSlot() == null, "nothing is enabled");
        same(EdgesState.Phase.OFF, rig.durable.phase(), "the state is off");
        same(12, rig.ports.visible.size(), "twelve visible changes in all");
        check(mostVisible(rig) <= EdgesEngine.CHURN_LIMIT, "and no more than twelve in ten minutes");
        rig.invariants("F1", true);
    }

    // ---- F2: an off after twelve idle minutes takes its own place in the window
    private static void f2() {
        Rig rig = new Rig();
        rig.ports.forcedMismatch = "no";
        rig.ports.failCommitNumber = 2;
        same("error:verify", rig.applyNoting(ISLAND), "a trial fails and its rollback is refused");
        rig.ports.forcedMismatch = null;
        long failed = rig.ports.clock;
        rig.ports.clock = failed + 12 * 60 * 1000;
        same("off", rig.apply("off"), "an off twelve minutes later");
        same(1, rig.durable.activeCount(rig.ports.clock, rig.ports.boot), "takes its own place in the window");
        rig.later(6000);
        int applied = 0;
        for (int i = 0; i < 12; i++) {
            String state = rig.apply(body(i));
            rig.later(6000);
            if (!state.equals("applied")) {
                break;
            }
            applied++;
        }
        same(10, applied, "ten more fit, and the eleventh is refused");
        check(mostVisible(rig) <= EdgesEngine.CHURN_LIMIT, "no ten minutes held more than twelve: " + mostVisible(rig));
        rig.invariants("F2", true);
    }

    // ---- F3: a failed write is not an answer, and nothing published contradicts what a restart does
    private static void f3() {
        Rig rig = new Rig();
        rig.store.failWhenKey = "answered.id";
        String id = rig.send("a", ISLAND);
        same("pending", rig.state(), "an apply whose answer cannot be recorded is not answered");
        check(rig.ports.enabledSlot() == null, "and its shape is not left enabled");
        check(!rig.quarantined(ISLAND), "nor held against the body");
        // The storage works again: the same request is taken and answered once, as applied.
        rig.store.failWhenKey = null;
        rig.engine.run();
        same("applied", rig.state(), "the next notification applies it");
        List<String> own = new ArrayList<>();
        for (String line : rig.ports.answers) {
            if (line.contains("n=" + id)) {
                own.add(line.substring(line.lastIndexOf("s=")));
            }
        }
        same(java.util.Arrays.asList("s=pending", "s=applied"), own, "one pending and one final answer, never an error and then a success");
        rig.invariants("F3", true);
        // A refusal that cannot be recorded is not published either.
        Rig refused = new Rig();
        // the first write is the request's own record, the second the refusal's
        refused.store.failFromCommit = 2;
        refused.ports.display = new EdgesShape.Display(1668, 2420, 320);
        refused.send("a", ISLAND);
        same("pending", refused.state(), "a refusal whose record failed leaves the property pending");
        refused.store.failFromCommit = 0;
        refused.engine.run();
        same("refused:range", refused.state(), "and is answered when the record can be written");
        // A check whose record failed: the same.
        Rig check = new Rig();
        check.store.failFromCommit = 1;
        check.send("c", "off");
        same("pending", check.state(), "a check whose record failed is not answered");
        check.invariants("F3 check", true);
    }

    // ---- F5: an off disables every enabled slot in one transaction
    private static void f5() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        rig.ports.outsideRegister(EdgesEngine.SLOT_B, rig.ports.slots.get(EdgesEngine.SLOT_A).shape, true);
        rig.outsideTouched = true;
        rig.later(6000);
        rig.ports.failCommitNumber = 2;
        same("error:commit", rig.apply("off"), "an off that the overlay manager refuses");
        check(rig.ports.slots.get("edges_a").enabled && rig.ports.slots.get("edges_b").enabled, "refused whole: both slots are still enabled");
        same(1, rig.durable.activeCount(rig.ports.clock, rig.ports.boot), "and the refused commit is not counted");
        rig.later(6000);
        same("off", rig.apply("off"), "a retry");
        check(rig.ports.log.contains("commit +null -edges_a -edges_b"), "disables both in one commit: " + rig.ports.log);
        same(2, rig.durable.activeCount(rig.ports.clock, rig.ports.boot), "which is counted once");
        check(rig.ports.enabledSlot() == null, "nothing is enabled");
        // Seven verified changes, a failed eighth whose rollback is refused, a shell that enables the first slot again, an off.
        Rig again = new Rig();
        applyMany(again, 7);
        again.ports.forcedMismatch = "no";
        again.ports.failCommitNumber = 9;
        again.applyNoting(body(7));
        again.ports.forcedMismatch = null;
        String candidate = again.ports.enabledSlot();
        String previous = candidate.equals("edges_a") ? "edges_b" : "edges_a";
        again.ports.outsideEnable(previous, true);
        again.outsideTouched = true;
        again.later(6000);
        same("off", again.apply("off"), "an off over two enabled slots");
        again.later(6000);
        for (int i = 0; i < 3; i++) {
            again.apply(body(20 + i));
            again.later(6000);
        }
        check(mostVisible(again) <= EdgesEngine.CHURN_LIMIT, "no more than twelve in ten minutes: " + mostVisible(again));
        again.invariants("F5", false);
    }

    // ---- EXTRA1: a promotion that cannot be recorded is not the body's failure
    private static void extra1() {
        Rig rig = new Rig();
        rig.store.failWhenKey = "answered.id";
        rig.send("a", ISLAND);
        check(!rig.quarantined(ISLAND), "the body that verified is not quarantined for a failed write");
        check(rig.ports.enabledSlot() == null, "and its shape is not left enabled");
        rig.store.failWhenKey = null;
        rig.later(6000);
        rig.engine.run();
        same("applied", rig.state(), "it applies when the write works");
        rig.invariants("EXTRA1", true);
    }

    // ---- EXTRA2: a rollback at boot is counted in the new boot
    private static void extra2() {
        Rig rig = new Rig();
        rig.ports.crashAfter = "commit";
        check(rig.sendKilled("a", ISLAND), "killed with the candidate enabled");
        rig.ports.crashAfter = null;
        rig.ports.boot = "boot-2";
        rig.restart();
        rig.ports.clock += 1000;
        rig.engine.onBoot();
        check(rig.ports.enabledSlot() == null, "the boot rolls the candidate back");
        same(1, rig.durable.activeCount(rig.ports.clock, "boot-2"), "and counts it in the new boot");
        same(0, rig.durable.activeCount(rig.ports.clock, "boot-1"), "the old boot's commits are not carried over");
        for (int i = 0; i < 4; i++) {
            rig.later(6000);
            same("applied", rig.apply(body(i)), "change " + (i + 1) + " of the new boot");
        }
        same(5, rig.durable.activeCount(rig.ports.clock, "boot-2"), "the boot's rollback and four changes");
        rig.invariants("EXTRA2", true);
    }

    // ---- EXTRA3: a slot that is enabled is never removed
    private static void extra3() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        rig.ports.outsideRegister(EdgesEngine.SLOT_B, rig.ports.slots.get(EdgesEngine.SLOT_A).shape, true);
        rig.outsideTouched = true;
        rig.later(6000);
        same("applied", rig.apply(ISLAND_RIGHT), "a new body over two enabled slots");
        check(rig.ports.violations.isEmpty(), "nothing enabled was unregistered: " + rig.ports.violations);
        same(1, rig.enabledCount(), "and one slot is in force");
        rig.invariants("EXTRA3", false);
    }

    // ---- A2: an unreadable snapshot is doubt, a missing one is a fresh store
    private static void unreadableSnapshot() {
        Rig fresh = new Rig();
        fresh.apply(ISLAND);
        fresh.store.disk.clear();
        fresh.store.cache.clear();
        fresh.restart();
        fresh.engine.reconcile();
        same("edges_a", fresh.ports.enabledSlot(), "a fresh store adopts what is enabled");
        same(EdgesState.Phase.ACTIVE, fresh.durable.phase(), "as what is in force");
        Rig doubt = new Rig();
        doubt.apply(ISLAND);
        doubt.outsideTouched = false;
        doubt.store.disk.clear();
        doubt.store.cache.clear();
        doubt.store.unreadable = true;
        doubt.restart();
        doubt.engine.reconcile();
        check(doubt.ports.enabledSlot() == null, "an unreadable snapshot turns what is enabled off");
        same(EdgesState.Phase.OFF, doubt.durable.phase(), "and the state is off");
        check(!doubt.store.unreadable, "the snapshot is replaced");
        doubt.ports.answer = "";
        doubt.engine.onBoot();
        same("v=1 n=boot g=- d=off s=off", doubt.ports.answer, "and the boot answers off");
        // The same when the phase is not one the helper wrote.
        Rig strange = new Rig();
        strange.apply(ISLAND);
        strange.store.cache.put("phase", "SOMETHING_ELSE");
        strange.store.disk.put("phase", "SOMETHING_ELSE");
        strange.restart();
        strange.engine.reconcile();
        check(strange.ports.enabledSlot() == null && strange.durable.phase() == EdgesState.Phase.OFF, "a phase that is not understood is doubt too");
        // An off that is owed and cannot be done now is done later.
        Rig owed = new Rig();
        owed.apply(ISLAND);
        owed.store.disk.clear();
        owed.store.cache.clear();
        owed.store.unreadable = true;
        owed.restart();
        owed.ports.failCommitNumber = 2;
        owed.engine.reconcile();
        check(owed.ports.enabledSlot() != null, "the overlay manager refused the disable");
        check(owed.engine.retryDelayMillis() > 0, "so it is owed and a retry is asked for");
        owed.later(EdgesEngine.RETRY_MILLIS);
        owed.ports.request = null;
        owed.engine.wake();
        check(owed.ports.enabledSlot() == null, "the retry turns it off");
        same(-1L, owed.engine.retryDelayMillis(), "and nothing is owed any more");
    }

    // ---- A2: a failed directory sync after the rename
    private static void failedDirectorySync() {
        // How many writes an apply makes, to fail the last one: the promotion with its answer.
        Rig dry = new Rig();
        int before = dry.store.commits;
        dry.apply(ISLAND);
        int writes = dry.store.commits - before;
        // The write that promotes fails after the file was replaced, and the process goes on.
        Rig rig = new Rig();
        rig.store.failAfterRename = writes;
        rig.send("a", ISLAND);
        same("error:commit", rig.state(), "a promotion that is not known to have reached storage is a failed commit");
        check(rig.ports.enabledSlot() == null, "the shape is rolled back");
        check(!rig.quarantined(ISLAND), "and the body is not held against");
        check(!rig.store.ambiguous, "the next write replaced the file whole");
        rig.invariants("directory sync, process goes on", true);
        // The process is killed instead: the next start reads the file, which holds the promotion that was verified.
        Rig killed = new Rig();
        killed.store.failAfterRename = writes;
        killed.store.killOnAmbiguous = true;
        check(killed.sendKilled("a", ISLAND), "killed right after the failed write");
        killed.store.failAfterRename = 0;
        killed.store.killOnAmbiguous = false;
        killed.restart();
        killed.engine.reconcile();
        killed.engine.run();
        same("applied", killed.state(), "the promotion that verified, and that the file holds, stands");
        check(killed.ports.enabledSlot() != null, "its shape is in force");
        killed.invariants("directory sync, killed", true);
    }

    // ---- A3: owed work waits for the window, and a wake-up does it
    private static void wakeUp() {
        Rig rig = new Rig();
        applyMany(rig, 10);
        // The eleventh fails verification; the process is killed after the rollback is recorded and before it is sent.
        rig.ports.forcedMismatch = "no";
        Killer killer = rig.killer();
        killer.killOn = "store ROLLING_BACK";
        check(rig.sendKilled("a", body(10)), "killed after the rollback was recorded");
        rig.ports.forcedMismatch = null;
        check(rig.ports.enabledSlot() != null, "the unverified shape is enabled");
        rig.restart();
        rig.ports.clock += 1000;
        // No call of reconcile: the wake-up does what the process start does.
        rig.engine.wake();
        check(rig.ports.enabledSlot() != null, "the window holds twelve: the rollback is owed, not done");
        same(EdgesState.Phase.NEEDS_ROLLBACK, rig.durable.phase(), "and recorded as owed");
        long delay = rig.engine.retryDelayMillis();
        long oldest = rig.durable.oldestActive(rig.ports.clock, rig.ports.boot);
        same(oldest + EdgesState.CHURN_WINDOW_MILLIS - rig.ports.clock, delay, "the wake-up is asked for when the oldest commit leaves the window");
        rig.ports.clock += delay - 1;
        rig.engine.wake();
        check(rig.ports.enabledSlot() != null, "a moment before it, nothing is done");
        rig.ports.clock += 1;
        rig.engine.wake();
        String shown = rig.ports.enabledSlot();
        same(rig.durable.goodSlot(), shown, "the slot that is enabled is the slot in force: the candidate is gone");
        same(-1L, rig.engine.retryDelayMillis(), "nothing is owed any more");
        same(EdgesState.Phase.ACTIVE, rig.durable.phase(), "settled");
        check(mostVisible(rig) <= EdgesEngine.CHURN_LIMIT, "no ten minutes held more than twelve: " + mostVisible(rig));
        rig.invariants("wake-up", true);
        // Work that is owed for another reason is tried again after the retry time.
        Rig failing = new Rig();
        failing.apply(ISLAND);
        failing.later(6000);
        failing.ports.forcedMismatch = "no";
        failing.ports.failCommitNumber = 3;
        failing.applyNoting(ISLAND_RIGHT);
        failing.ports.forcedMismatch = null;
        same(EdgesEngine.RETRY_MILLIS, failing.engine.retryDelayMillis(), "an owed rollback that the overlay manager refused is retried after a minute");
        failing.later(EdgesEngine.RETRY_MILLIS);
        failing.engine.wake();
        same("edges_a", failing.ports.enabledSlot(), "and done");
        same(-1L, failing.engine.retryDelayMillis(), "with nothing owed after it");
        failing.invariants("retry", true);
    }

    // ---- A4: a transaction that took effect and said it did not
    private static void lostReply() {
        // The enable takes effect, and the reply is lost: the candidate is enabled, so it is verified; the commit stays counted.
        Rig rig = new Rig();
        rig.ports.failAfterEffectNumber = 1;
        same("applied", rig.apply(ISLAND), "an enable whose reply was lost is verified and applied");
        same(1, rig.durable.activeCount(rig.ports.clock, rig.ports.boot), "and counted");
        check(rig.ports.enabledSlot() != null, "enabled");
        rig.invariants("lost reply, enable", true);
        // The rollback takes effect, and the reply is lost: the candidate is gone, and the commit is counted.
        Rig rolled = new Rig();
        rolled.ports.forcedMismatch = "no";
        rolled.ports.failAfterEffectNumber = 2;
        same("error:verify", rolled.applyNoting(ISLAND), "a failed trial whose rollback reply was lost");
        check(rolled.ports.enabledSlot() == null, "is rolled back");
        same(2, rolled.durable.activeCount(rolled.ports.clock, rolled.ports.boot), "and both commits are counted");
        rolled.invariants("lost reply, rollback", true);
        // The disable of an off takes effect, and the reply is lost.
        Rig off = new Rig();
        off.apply(ISLAND);
        off.later(6000);
        off.ports.failAfterEffectNumber = 2;
        same("off", off.apply("off"), "an off whose reply was lost is off");
        same(2, off.durable.activeCount(off.ports.clock, off.ports.boot), "and counted");
        off.invariants("lost reply, off", true);
        // A transaction that is refused and changes nothing gives its count back.
        Rig refused = new Rig();
        refused.apply(ISLAND);
        refused.later(6000);
        refused.ports.failCommitNumber = 2;
        same("error:commit", refused.apply(ISLAND_RIGHT), "a refused enable");
        same(1, refused.durable.activeCount(refused.ports.clock, refused.ports.boot), "is not counted");
        refused.invariants("lost reply, refused", true);
    }

    // ---- A5: the verdict is recorded before it is acted on
    private static void outcomeRecord() {
        EdgesShape.Display parity = new EdgesShape.Display(805, 1748, 320);
        // An inconclusive verdict is recorded, and a kill after that rolls back with no quarantine.
        Rig rig = new Rig();
        rig.ports.perturb = observed -> observed.padding += 9;
        rig.ports.onPoll = () -> rig.ports.display = parity;
        Killer killer = rig.killer();
        killer.killOn = "store ROLLING_BACK INCONCLUSIVE";
        check(rig.sendKilled("a", ISLAND), "killed after the inconclusive verdict was recorded");
        rig.ports.perturb = null;
        rig.ports.onPoll = null;
        rig.ports.display = new EdgesShape.Display(804, 1748, 320);
        check(rig.ports.enabledSlot() != null, "the candidate is still enabled");
        rig.restart();
        rig.engine.reconcile();
        check(rig.ports.enabledSlot() == null, "the restart rolls it back");
        check(!rig.quarantined(ISLAND), "with no quarantine: the verdict was no failure of the body");
        // A failed verdict is recorded with its quarantine, once.
        Rig failed = new Rig();
        failed.ports.forcedMismatch = "no";
        Killer second = failed.killer();
        second.killOn = "store ROLLING_BACK FAILED";
        check(failed.sendKilled("a", ISLAND), "killed after the failed verdict was recorded");
        failed.ports.forcedMismatch = null;
        failed.restart();
        failed.engine.reconcile();
        check(failed.quarantined(ISLAND), "the body is quarantined");
        failed.ports.boot = "boot-2";
        failed.restart();
        failed.engine.onBoot();
        failed.later(6000);
        check(!failed.quarantined(ISLAND), "once: one failure refuses it for the rest of that boot only");
        // A kill before anything was recorded: the trial is interrupted, and quarantined once.
        Rig before = new Rig();
        Killer third = before.killer();
        third.killOn = "store VERIFYING";
        check(before.sendKilled("a", ISLAND), "killed with the candidate enabled, before the verdict");
        before.restart();
        before.engine.reconcile();
        check(before.ports.enabledSlot() == null, "rolled back");
        check(before.quarantined(ISLAND), "an interrupted trial is quarantined by the standing rule");
        before.restart();
        before.engine.reconcile();
        before.ports.boot = "boot-2";
        before.engine.onBoot();
        check(!before.quarantined(ISLAND), "once");
        // An off over a trial whose rollback is owed, after an outside client disabled the candidate: it quarantines
        // only a body whose recorded outcome is failed, and that was done when the outcome was recorded.
        for (boolean failedOutcome : new boolean[] {true, false}) {
            Rig owed = new Rig();
            owed.apply(ISLAND);
            owed.later(6000);
            if (failedOutcome) {
                owed.ports.forcedMismatch = "no";
            } else {
                owed.ports.perturb = observed -> observed.padding += 9;
                owed.ports.onPoll = () -> owed.ports.display = parity;
            }
            owed.ports.failCommitNumber = 3;
            owed.send("a", ISLAND_RIGHT);
            owed.ports.forcedMismatch = null;
            owed.ports.perturb = null;
            owed.ports.onPoll = null;
            owed.ports.display = new EdgesShape.Display(804, 1748, 320);
            same(EdgesState.Phase.NEEDS_ROLLBACK, owed.durable.phase(), "the rollback is owed");
            owed.ports.outsideEnable(owed.ports.enabledSlot(), false);
            owed.outsideTouched = true;
            owed.later(6000);
            same("off", owed.apply("off"), "an off with every slot disabled");
            same(failedOutcome, owed.quarantined(ISLAND_RIGHT), "quarantined only when the recorded outcome is failed (" + failedOutcome + ")");
            same(EdgesState.Phase.OFF, owed.durable.phase(), "and off");
        }
    }

    // ---- the oracle watches the display, not the calls
    private static void oracle() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        int seen = rig.ports.visible.size();
        try {
            rig.ports.unregister(EdgesEngine.SLOT_A);
        } catch (EdgesPorts.EdgesException e) {
            check(false, "the unregister is accepted");
        }
        same(seen + 1, rig.ports.visible.size(), "an unregister of an enabled slot is a visible change, though no commit made it");
        check(!rig.ports.violations.isEmpty(), "and a violation");
        Rig outside = new Rig();
        outside.apply(ISLAND);
        int before = outside.ports.visible.size();
        outside.ports.outsideEnable(EdgesEngine.SLOT_A, false);
        same(before, outside.ports.visible.size(), "a change from outside is not the helper's");
        same(1, outside.ports.visibleOutside.size(), "and is counted apart");
    }

    public static void main(String[] args) {
        r2();
        f1();
        f2();
        f3();
        f5();
        extra1();
        extra2();
        extra3();
        unreadableSnapshot();
        failedDirectorySync();
        wakeUp();
        lostReply();
        outcomeRecord();
        oracle();
        System.out.println(checks + " checks");
        System.out.println("PASS");
    }
}
