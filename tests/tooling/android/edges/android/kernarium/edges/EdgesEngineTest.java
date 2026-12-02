// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;

/**
 * The helper's logic against a fake overlay manager, a fake display and a fake clock: the answered-id test, checks
 * that only read, the slot plan, the verification, the commit ledger and the spacing, the quarantine, the answer
 * record, the user scope and the boot answers. The invariants of {@link Rig} are checked at the end of each scenario.
 * What a failure or a kill in the middle of an operation leaves is {@link EdgesReplayTest}'s, {@link EdgesCrashTest}'s
 * and {@link EdgesModelTest}'s.
 */
public final class EdgesEngineTest {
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

    private static String canonical(String body) {
        return Rig.canonical(body);
    }

    // ---- the answered id comes first
    private static void answeredId() {
        Rig rig = new Rig();
        String id = rig.send("a", ISLAND);
        same("applied", rig.state(), "the first apply");
        same(Arrays.asList("v=1 n=" + id + " g=1 d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=pending",
                "v=1 n=" + id + " g=1 d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied"), rig.ports.answers, "pending, then the final answer");
        int commits = rig.ports.count("commit");
        int writes = rig.ports.answers.size();
        for (int i = 0; i < 100; i++) {
            rig.engine.run();
        }
        same(commits, rig.ports.count("commit"), "100 bare notifications commit nothing");
        same(writes, rig.ports.answers.size(), "100 bare notifications write nothing (and never `pending`)");
        // The property lost the final answer: the run restores it, and writes no `pending`.
        String final_ = rig.ports.answer;
        rig.ports.answer = "";
        rig.engine.run();
        same(final_, rig.ports.answer, "a lost final answer is restored");
        same(1, rig.pendings(), "still one `pending`");
        // Another process (a restart) answers the same: the id is durable for the boot.
        rig.ports.answer = "";
        rig.restart();
        rig.engine.run();
        same(final_, rig.ports.answer, "restored after a restart");
        same(1, rig.pendings(), "no `pending` after a restart either");
        // The persisted request is not asked again after a boot: the answered id outlives it.
        rig.ports.boot = "boot-2";
        rig.engine.onBoot();
        same(commits, rig.ports.count("commit"), "a boot never commits a request");
        int bootWrites = rig.ports.answers.size();
        rig.engine.run();
        same(commits, rig.ports.count("commit"), "a bare notification after a boot commits nothing");
        same(bootWrites, rig.ports.answers.size(), "and writes nothing, not even the old final answer");
        // A syntax refusal is written once, not at every notification.
        rig.ports.request = "garbage";
        rig.engine.run();
        int n = rig.ports.answers.size();
        rig.engine.run();
        same(n, rig.ports.answers.size(), "a refusal that stands is not written again");
        same("v=1 n=- g=- d=- s=refused:syntax", rig.ports.answer, "the refusal of a line with no id");
        rig.invariants("answered id", false);
    }

    // ---- checks only read
    private static void checks() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        int before = rig.ports.log.size();
        String id = rig.send("c", ISLAND);
        same("applied", rig.state(), "a check of what is in force");
        same("v=1 n=" + id + " g=" + rig.ids + " d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied", rig.ports.answer, "the check's own answer");
        check(rig.noTransaction(before), "a check commits nothing");
        // A shell disabled the good slot behind the helper's back: a check answers lost, for its own id, and changes nothing.
        rig.ports.slots.get(EdgesEngine.SLOT_A).enabled = false;
        before = rig.ports.log.size();
        id = rig.send("c", ISLAND);
        same("v=1 n=" + id + " g=" + rig.ids + " d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=lost", rig.ports.answer, "lost for the check's own id and generation");
        check(rig.noTransaction(before), "a check that finds the state lost repairs nothing");
        check(!rig.ports.slots.get(EdgesEngine.SLOT_A).enabled, "the slot is still disabled");
        // A check of another body than the one in force is lost too, and a check on a mismatching display.
        rig.ports.slots.get(EdgesEngine.SLOT_A).enabled = true;
        before = rig.ports.log.size();
        rig.send("c", ISLAND_RIGHT);
        same("lost", rig.state(), "a check of another body");
        rig.ports.perturb = observed -> observed.padding += 9;
        rig.send("c", ISLAND);
        same("lost", rig.state(), "a check on a display that no longer shows the shape");
        rig.ports.perturb = null;
        check(rig.noTransaction(before), "no check commits, registers or unregisters");
        // A check of off.
        rig.send("c", "off");
        same("lost", rig.state(), "a check of off while a slot is enabled");
        // The next apply repairs it.
        rig.ports.slots.get(EdgesEngine.SLOT_A).enabled = false;
        before = rig.ports.log.size();
        rig.send("a", ISLAND);
        same("applied", rig.state(), "the apply that repairs");
        check(!rig.noTransaction(before), "the repairing apply commits as new");
        // A duplicate apply that holds commits nothing; one whose state does not hold commits as new.
        before = rig.ports.log.size();
        rig.send("a", ISLAND);
        same("applied", rig.state(), "a duplicate apply");
        check(rig.noTransaction(before), "a duplicate that holds commits nothing");
        // The ranges are those of the current mode, for a check too.
        rig.ports.display = new EdgesShape.Display(1668, 2420, 320);
        rig.send("c", ISLAND);
        same("refused:range", rig.state(), "a check after the display became a large screen");
        rig.ports.display = new EdgesShape.Display(804, 1748, 320);
        // A check of off with nothing enabled.
        Rig empty = new Rig();
        empty.send("c", "off");
        same("off", empty.state(), "a check of off while nothing is enabled");
        // Checks and duplicates never count against the churn limit.
        for (int i = 0; i < 40; i++) {
            rig.send("c", ISLAND);
            rig.send("a", ISLAND);
        }
        rig.ports.clock += 6000;
        rig.send("a", ISLAND_RIGHT);
        same("applied", rig.state(), "a new shape after 80 checks and duplicates");
        rig.invariants("checks", true);
    }

    /** Review R7 and amendment A1: a check keeps the recorded-body and the exclusive-slot tests. */
    private static void checkKeepsTheRecord() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        // A shell registers the other slot with the very same shape and enables it as well: the display shows what A
        // requires, and both slots are enabled.
        rig.ports.outsideRegister(EdgesEngine.SLOT_B, rig.ports.slots.get(EdgesEngine.SLOT_A).shape, true);
        rig.outsideTouched = true;
        for (boolean restart : new boolean[] {false, true}) {
            if (restart) {
                rig.restart();
            }
            int before = rig.ports.log.size();
            rig.send("c", ISLAND);
            same("lost", rig.state(), "with A recorded and both slots enabled a check says lost, never applied (restart " + restart + ")");
            check(rig.noTransaction(before), "and it repairs nothing");
        }
        // A cold check after the state lost its body: the slot is adopted, its body is unknown, and the check says lost.
        Rig lost = new Rig();
        lost.apply(ISLAND);
        lost.store.disk.clear();
        lost.store.cache.clear();
        lost.restart();
        lost.send("c", ISLAND);
        same("lost", lost.state(), "a slot of unknown body is not claimed as the requested one");
        lost.invariants("check keeps the record", false);
    }

    // ---- the slot plan
    private static void slotsPlan() {
        Rig rig = new Rig();
        // The first apply: no slot exists, nothing is unregistered, nothing disabled.
        same("applied", rig.apply(ISLAND), "the first apply");
        check(rig.ports.count("unregister") == 0, "no unregister on the first apply");
        check(rig.ports.log.contains("register edges_a"), "the first slot is edges_a");
        check(rig.ports.log.contains("commit +edges_a -null"), "one enable, and no disable of a slot that does not exist");
        // A good slot: the candidate is the other one, and the old one stays registered, disabled.
        rig.ports.clock += 6000;
        same("applied", rig.apply(ISLAND_RIGHT), "the second apply");
        check(rig.ports.log.contains("register edges_b") && rig.ports.log.contains("commit +edges_b -edges_a"), "the candidate is the other slot");
        check(rig.ports.slots.containsKey("edges_a") && !rig.ports.slots.get("edges_a").enabled, "the previous slot stays registered, disabled");
        // A leftover candidate (the previous slot) is unregistered in a transaction of its own before it is registered.
        rig.ports.clock += 6000;
        rig.apply(CORNERS);
        int unregister = rig.ports.log.indexOf("unregister edges_a");
        int register = rig.ports.log.lastIndexOf("register edges_a");
        check(unregister >= 0 && unregister < register, "unregister, then register, each on its own");
        // Off: one transaction disables the enabled slot, which stays registered; off when off commits nothing.
        rig.ports.clock += 6000;
        same("off", rig.apply("off"), "off");
        check(rig.ports.enabledSlot() == null && rig.ports.slots.containsKey("edges_a"), "the slot stays, disabled");
        int before = rig.ports.log.size();
        same("off", rig.apply("off"), "off when off");
        check(rig.noTransaction(before), "off when already off commits nothing");
        // After off, the next apply is a first apply with a leftover slot.
        rig.ports.clock += 6000;
        same("applied", rig.apply(ISLAND), "an apply after off");
        rig.invariants("slot plan", true);
        // The trial record is written, and its write returned true, before the enable is sent: when it cannot be
        // written nothing is enabled and nothing is answered (the host times out).
        Rig failing = new Rig();
        // the first write is the request's own record (see EdgesAdoptTest.requestRecordedFirst), the second the trial's
        failing.store.failFromCommit = 2;
        same("pending", failing.apply(ISLAND), "a trial that cannot be recorded is not answered");
        check(failing.ports.count("commit") == 0, "no enable is sent when the trial was not recorded");
        // A refused commit answers error:commit and leaves no trial.
        Rig refused = new Rig();
        refused.ports.failCommitNumber = 1;
        same("error:commit", refused.apply(ISLAND), "a commit the overlay manager refuses");
        same(null, refused.durable.trial(), "no trial after a refused commit");
        same(0, refused.durable.activeCount(refused.ports.clock, refused.ports.boot), "and nothing is counted for it");
        check(refused.ports.enabledSlot() == null, "nothing enabled");
        same("applied", refused.apply(ISLAND), "the next request is not refused for it, nor made to wait");
        refused.invariants("refused commit", true);
    }

    // ---- verification
    private static void verification() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        int begin = rig.ports.log.indexOf("begin-verification");
        int commit = -1;
        for (int i = 0; i < rig.ports.log.size(); i++) {
            if (rig.ports.log.get(i).startsWith("commit +")) {
                commit = i;
            }
        }
        check(begin >= 0 && begin < commit, "the listener is registered before the commit");
        // For the display's actual rotation.
        Rig turned = new Rig();
        turned.ports.rotation = 1;
        same("applied", turned.apply(ISLAND), "a display turned a quarter turn shows the turned shape");
        turned.ports.rotation = 3;
        same("applied", turned.apply(ISLAND_RIGHT), "and the other way");
        // A shape shifted sideways at the same size fails and is rolled back.
        Rig bad = new Rig();
        same("applied", bad.apply(ISLAND), "a first shape");
        bad.ports.perturb = observed -> {
            int[] top = observed.bounds[1];
            if (top != null) {
                observed.bounds[1] = new int[] {top[0] + 1, top[1], top[2] + 1, top[3]};
            }
        };
        same("error:verify", bad.applyNoting(ISLAND_RIGHT), "a shifted capsule does not verify");
        bad.ports.perturb = null;
        same("edges_a", bad.durable.goodSlot(), "the slot that was in force is back");
        check(bad.ports.slots.get("edges_a").enabled && !bad.ports.slots.get("edges_b").enabled, "rolled back in the overlay manager");
        same(null, bad.durable.trial(), "no trial is left");
        same(canonical(ISLAND), bad.durable.goodBody(), "the body in force is the earlier one");
        same("refused:quarantined", bad.apply(ISLAND_RIGHT), "the failed body is refused for the rest of the boot");
        // A failed first shape rolls back to off.
        Rig first = new Rig();
        first.ports.forcedMismatch = "no";
        same("error:verify", first.apply(ISLAND), "a first shape that does not verify");
        check(first.ports.enabledSlot() == null, "rolled back to off");
        same(null, first.durable.goodSlot(), "no slot in force");
        // One transaction restores: enable the previous, disable the candidate.
        check(bad.ports.log.contains("commit +edges_a -edges_b"), "one transaction restores the previous slot");
        bad.invariants("verification", true);
        first.invariants("verification", true);
    }

    // ---- the ledger and the spacing
    private static void budgetAndChurn() {
        Rig rig = new Rig();
        long start = rig.ports.clock;
        String[] bodies = {ISLAND, ISLAND_RIGHT};
        // A trial is admitted with room for its rollback, so the limit of 12 holds 11 changes that succeed.
        for (int i = 0; i < 11; i++) {
            same("applied", rig.apply(bodies[i % 2]), "change " + (i + 1));
            rig.ports.clock += 6000;
        }
        for (int i = 1; i < rig.ports.commitTimes.size(); i++) {
            check(rig.ports.commitTimes.get(i) - rig.ports.commitTimes.get(i - 1) >= 5000, "commits are at least 5 s apart");
        }
        String twelfth = rig.apply(bodies[1]);
        same("refused:busy", twelfth, "two shapes alternated every 6 s reach the limit at the 12th change");
        same("edges_a", rig.durable.goodSlot(), "the last verified shape stays");
        // The limit lifts as the oldest commit leaves the window.
        long oldest = rig.ports.commitTimes.get(0);
        rig.ports.clock = oldest + EdgesState.CHURN_WINDOW_MILLIS - 1;
        same("refused:busy", rig.apply(bodies[1]), "still busy while the oldest is inside the window");
        rig.ports.clock = oldest + EdgesState.CHURN_WINDOW_MILLIS + 1;
        same("applied", rig.apply(bodies[1]), "free again once the oldest has left");
        check(rig.ports.clock > start, "the clock moved");
        rig.invariants("churn", true);

        // A failed trial is two commits.
        Rig fails = new Rig();
        String[] distinct = new String[7];
        for (int i = 0; i < distinct.length; i++) {
            distinct[i] = "top=" + i + ",28,189,73 bottom=322,68 rt=124 rb=124 pad=37";
        }
        fails.ports.forcedMismatch = "no";
        for (int i = 0; i < 6; i++) {
            same("error:verify", fails.apply(distinct[i]), "failed trial " + (i + 1));
            fails.ports.clock += 6000;
        }
        same("refused:busy", fails.apply(distinct[6]), "six failed trials (12 commits) reach the limit");
        fails.invariants("failed trials", true);

        // Spacing: the second commit waits for the window, and a newer request replaces the waiting one.
        Rig wait = new Rig();
        wait.apply(ISLAND);
        long t = wait.ports.clock;
        wait.send("a", ISLAND_RIGHT);
        same("applied", wait.state(), "an apply right after the first");
        check(wait.ports.clock - t >= 5000 - 1, "it waited for the 5 s window: " + (wait.ports.clock - t));
        // Newest replaces: the key changes while the apply waits.
        Rig replace = new Rig();
        replace.apply(ISLAND);
        int commits = replace.ports.count("commit");
        String second = String.format("%08x", 0x5000);
        String firstId = String.format("%08x", 0x4000);
        replace.ports.request = "v=1 n=" + firstId + " g=7 m=a " + ISLAND_RIGHT;
        replace.ports.onSleep = () -> {
            replace.ports.onSleep = null;
            replace.ports.request = "v=1 n=" + second + " g=8 m=a " + CORNERS;
        };
        replace.engine.run();
        for (String line : replace.ports.answers) {
            check(!line.contains("n=" + firstId) || line.endsWith("s=pending"), "the replaced request gets no final answer: " + line);
        }
        check(replace.ports.answer.contains("n=" + second) && replace.ports.answer.endsWith("s=applied"), "the newer request is applied: " + replace.ports.answer);
        same(commits + 1, replace.ports.count("commit"), "one commit for the two requests");
        // The ledger is for one boot: the next boot starts empty.
        String boot = replace.ports.boot;
        check(replace.durable.activeCount(replace.ports.clock, boot) > 0, "commits are counted in the state");
        replace.ports.boot = "boot-2";
        replace.engine.onBoot();
        same(0, replace.durable.activeCount(replace.ports.clock, "boot-2"), "the next boot's ledger is empty");
        same(-1L, replace.durable.lastCommit(replace.ports.clock, "boot-2"), "and has no last commit");
        check(replace.durable.goodSlot() != null, "the slot in force survives the boot");
    }

    // ---- the quarantine
    private static void quarantine() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        rig.ports.forcedMismatch = "no";
        rig.ports.clock += 6000;
        same("error:verify", rig.apply(ISLAND_RIGHT), "the first failure");
        same("refused:quarantined", rig.apply(ISLAND_RIGHT), "refused for the rest of that boot");
        // After the next boot one fresh request may try it again.
        rig.ports.boot = "boot-2";
        rig.engine.onBoot();
        rig.ports.clock += 6000;
        same("error:verify", rig.apply(ISLAND_RIGHT), "a fresh request after the boot is tried, and fails again");
        rig.ports.boot = "boot-3";
        rig.engine.onBoot();
        same("refused:quarantined", rig.apply(ISLAND_RIGHT), "a second failed trial quarantines it until the fingerprint changes");
        rig.ports.boot = "boot-4";
        rig.engine.onBoot();
        same("refused:quarantined", rig.apply(ISLAND_RIGHT), "still, boots later");
        // A new image lifts it.
        rig.ports.fingerprint = "fingerprint-2";
        rig.ports.forcedMismatch = null;
        rig.ports.clock += 6000;
        same("applied", rig.apply(ISLAND_RIGHT), "a new build fingerprint lifts the quarantine");
        // Off is never quarantined, and other bodies are not.
        same("applied", rig.apply(ISLAND), "another body");
    }

    /** Amendment A6: the key is the whole canonical body, the quarantine is small, and a new image empties it. */
    private static void quarantineKeys() {
        Rig rig = new Rig();
        rig.ports.forcedMismatch = "no";
        String[] bodies = new String[EdgesState.QUARANTINE_CAP + 2];
        for (int i = 0; i < bodies.length; i++) {
            bodies[i] = "top=" + i + ",28,189,73 bottom=322,68 rt=124 rb=124 pad=37";
            same("error:verify", rig.apply(bodies[i]), "failed body " + i);
            rig.ports.clock += EdgesState.CHURN_WINDOW_MILLIS + 1;
            check(rig.store.cache.containsKey("quarantine." + EdgesRequest.sha256(canonical(bodies[i]))),
                    "the key is the SHA-256 of the whole canonical body");
        }
        check(!rig.store.cache.containsKey("quarantine." + EdgesRequest.digest(canonical(bodies[0]))), "and not the wire digest");
        same(EdgesState.QUARANTINE_CAP, rig.durable.quarantineSize(), "the quarantine is capped");
        check(!rig.quarantined(bodies[0]) && !rig.quarantined(bodies[1]), "the oldest are dropped");
        check(rig.quarantined(bodies[bodies.length - 1]) && rig.quarantined(bodies[2]), "the newest stay");
        int rows = 0;
        for (String key : rig.store.cache.keySet()) {
            if (key.startsWith("quarantine.") && key.length() == "quarantine.".length() + 64) {
                rows++;
            }
        }
        same(EdgesState.QUARANTINE_CAP, rows, "and the dropped rows are gone from the file");
        // A new image: the old rows are not read, and the next failure writes only its own.
        rig.ports.fingerprint = "fingerprint-2";
        check(!rig.quarantined(bodies[bodies.length - 1]), "a quarantine is for the image that earned it");
        same("error:verify", rig.apply(bodies[0]), "a body of the earlier image fails again");
        same(1, rig.durable.quarantineSize(), "and the old rows were emptied by the write");
        rows = 0;
        for (String key : rig.store.cache.keySet()) {
            if (key.startsWith("quarantine.") && key.length() == "quarantine.".length() + 64) {
                rows++;
            }
        }
        same(1, rows, "in the file too");
        rig.invariants("quarantine keys", true);
    }

    // ---- the id outlives the boot
    private static void answeredAcrossBoot() {
        Rig rig = new Rig();
        String id = rig.send("a", ISLAND);
        String applied = rig.ports.answer;
        check(applied.contains("n=" + id), "the request was answered");
        // A shell disabled the slot, and the guest rebooted: the property is empty and the boot counter moved on.
        rig.ports.slots.get(EdgesEngine.SLOT_A).enabled = false;
        rig.outsideTouched = true;
        rig.ports.boot = "boot-2";
        rig.ports.answer = "";
        rig.restart();
        rig.engine.onBoot();
        same("v=1 n=boot g=- d=off s=off", rig.ports.answer, "the boot answer");
        int commits = rig.ports.count("commit");
        int writes = rig.ports.answers.size();
        for (int i = 0; i < 3; i++) {
            rig.engine.run();
            rig.engine.onBootCompleted();
        }
        same(commits, rig.ports.count("commit"), "a bare notification after the reboot commits nothing");
        same(writes, rig.ports.answers.size(), "writes nothing, and does not bring back the old answer");
        check(rig.ports.enabledSlot() == null, "the old shape is not enabled again");
        // The host's own request, with its own id, is taken.
        rig.ports.clock += 6000;
        same("applied", rig.apply(ISLAND), "a new request is taken");
        check(rig.ports.enabledSlot() != null, "and puts the shape in force");
        // The helper that died before it saw LOCKED_BOOT_COMPLETED: the commits of the earlier boot do not delay a
        // change and do not count against it.
        Rig late = new Rig();
        String[] bodies = {ISLAND, ISLAND_RIGHT};
        for (int i = 0; i < 11; i++) {
            same("applied", late.apply(bodies[i % 2]), "change " + (i + 1));
            late.ports.clock += i == 10 ? 1000 : 6000;
        }
        same("refused:busy", late.apply(CORNERS), "eleven changes fill the window");
        late.ports.boot = "boot-2";
        late.restart();
        late.engine.onBootCompleted();
        long at = late.ports.clock;
        same("applied", late.apply(CORNERS), "the first change of the next boot is not held back by the earlier boot's count");
        check(late.ports.clock - at < 1000, "nor made to wait for the earlier boot's last commit: " + (late.ports.clock - at));
    }

    // ---- off supersedes a trial, and nothing brings a shape back after it
    private static void offSupersedes() {
        // A is verified; B fails verification and its rollback is refused once: the trial stays, B enabled.
        Rig rig = new Rig();
        rig.apply(ISLAND);
        rig.ports.clock += 6000;
        rig.ports.forcedMismatch = "no";
        rig.ports.failCommitNumber = 3;
        same("error:verify", rig.applyNoting(ISLAND_RIGHT), "B fails verification");
        rig.ports.forcedMismatch = null;
        same(EdgesState.Phase.NEEDS_ROLLBACK, rig.durable.phase(), "its rollback was refused, so it is owed");
        same("edges_b", rig.ports.enabledSlot(), "and the unverified shape is enabled");
        rig.ports.clock += 6000;
        same("off", rig.apply("off"), "off supersedes the trial");
        check(rig.ports.enabledSlot() == null, "nothing is enabled: the previous shape is not put back");
        same(null, rig.durable.trial(), "the trial is gone");
        same(EdgesState.Phase.OFF, rig.durable.phase(), "and the state is off");
        rig.restart();
        rig.engine.reconcile();
        rig.ports.clock += EdgesState.CHURN_WINDOW_MILLIS;
        rig.engine.reconcile();
        check(rig.ports.enabledSlot() == null, "a restart brings nothing back");
        check(rig.quarantined(ISLAND_RIGHT), "the body that failed stays quarantined");
        rig.invariants("off supersedes", true);
        // An off whose commit is refused leaves an off owed, which is done and never puts a shape back.
        Rig again = new Rig();
        again.apply(ISLAND);
        again.ports.clock += 6000;
        again.ports.failCommitNumber = 2;
        same("error:commit", again.apply("off"), "an off that the overlay manager refuses");
        same(EdgesState.Phase.ACTIVE, again.durable.phase(), "leaves what was in force");
        check(again.ports.enabledSlot() != null, "enabled, and the host was told so");
        again.ports.clock += 6000;
        same("off", again.apply("off"), "the next off goes through");
        again.invariants("refused off", true);
    }

    // ---- review R7: what a shell changed is left to a check to report and to the next apply to put right
    private static void driftIsNotRepaired() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        rig.ports.clock += 6000;
        rig.apply(ISLAND_RIGHT);
        rig.ports.clock += 6000;
        rig.apply(CORNERS);
        String good = rig.ports.enabledSlot();
        String other = EdgesEngine.SLOT_A.equals(good) ? EdgesEngine.SLOT_B : EdgesEngine.SLOT_A;
        // The shell enables the other slot too, and the helper restarts.
        rig.ports.outsideEnable(other, true);
        rig.outsideTouched = true;
        rig.restart();
        int before = rig.ports.log.size();
        String id = rig.send("c", CORNERS);
        same("v=1 n=" + id + " g=" + rig.ids + " d=" + EdgesRequest.digest(canonical(CORNERS)) + " s=lost", rig.ports.answer,
                "the first check on a cold start answers lost");
        check(rig.noTransaction(before), "and changed nothing");
        check(rig.ports.slots.get(other).enabled, "the other slot is still enabled");
        // An apply puts it right, and only an apply: the slot that is not in force is disabled in a commit of its own.
        rig.ports.clock += 6000;
        before = rig.ports.log.size();
        same("applied", rig.apply(CORNERS), "the apply that repairs");
        same(1, rig.enabledCount(), "one slot is enabled afterwards");
        check(!rig.ports.log.subList(before, rig.ports.log.size()).contains("unregister " + good), "the slot in force is not removed");
        // The same for a body that is not the one in force: the stray slot is disabled before a candidate replaces it.
        Rig stray = new Rig();
        stray.apply(ISLAND);
        stray.ports.outsideRegister(EdgesEngine.SLOT_B, stray.ports.slots.get(EdgesEngine.SLOT_A).shape, true);
        stray.outsideTouched = true;
        stray.ports.clock += 6000;
        same("applied", stray.apply(ISLAND_RIGHT), "an apply of a new body over two enabled slots");
        check(stray.ports.violations.isEmpty(), "no slot that was enabled was unregistered: " + stray.ports.violations);
        same(1, stray.enabledCount(), "one slot is in force");
        // A recorded trial is still settled at a start, whatever the first request is.
        Rig tried = new Rig();
        tried.apply(ISLAND);
        tried.ports.clock += 6000;
        tried.ports.crashAfter = "commit";
        try {
            tried.apply(ISLAND_RIGHT);
        } catch (FakePorts.Crash crash) {
            tried.ports.crashAfter = null;
        }
        tried.restart();
        tried.send("c", ISLAND);
        same("applied", tried.state(), "a check after a kill in a trial settles first and then verifies");
        same("edges_a", tried.ports.enabledSlot(), "the slot that was in force is back");
        tried.invariants("drift", true);
    }

    // ---- review R1: the status bar keeps room whatever the shape
    private static void room() {
        EdgesShape.Display eight = new EdgesShape.Display(800, 1600, 320);
        Rig rig = new Rig();
        rig.ports.display = eight;
        same("refused:range", rig.apply("top=- bottom=- rt=400 rb=400 pad=400"), "radii and padding that fill the width, with no piece");
        same("refused:range", rig.apply("top=- bottom=322,68 rt=400 rb=400 pad=400"), "the same with a band");
        same("refused:range", rig.apply("top=- bottom=- rt=300 rb=300 pad=201"), "a padding that leaves less than half the width");
        same("applied", rig.apply("top=- bottom=- rt=300 rb=300 pad=200"), "a padding that leaves half the width");
        rig.ports.clock += 6000;
        same("applied", rig.apply("top=- bottom=322,68 rt=300 rb=300 pad=200"), "and with a band");
        check(rig.ports.enabledSlot() != null, "it is in force");
        // The room is judged on the pixels the piece has: a centred piece is widened by a pixel on an odd difference,
        // which takes half a pixel from each side.
        EdgesShape.Display odd = new EdgesShape.Display(801, 1600, 320);
        EdgesRequest.Body body = EdgesRequest.parse("v=1 n=00000000 g=1 m=a top=0,0,300,10 bottom=- rt=100 rb=100 pad=" + 100).body;
        check(EdgesShape.legal(body, odd), "a centred piece with room on both sides");
        EdgesRequest.Body tight = EdgesRequest.parse("v=1 n=00000000 g=1 m=a top=0,0,400,10 bottom=- rt=100 rb=100 pad=100").body;
        EdgesShape.Shape shape = EdgesShape.build(tight, odd);
        check(shape != null && shape.top[2] - shape.top[0] == 401, "the piece is widened to 401 on an odd display");
        check(!EdgesShape.legal(EdgesRequest.parse("v=1 n=00000000 g=1 m=a top=r:0,0,401,10 bottom=- rt=0 rb=0 pad=0").body, odd),
                "an edge piece of 401 leaves 400 of 801, less than half");
        check(EdgesShape.legal(EdgesRequest.parse("v=1 n=00000000 g=1 m=a top=r:0,0,400,10 bottom=- rt=0 rb=0 pad=0").body, odd),
                "an edge piece of 400 leaves 401");
    }

    // ---- review R1 (second round): the status bar of a display that turns is as wide as its short side
    private static void roomTurned() {
        // 1748x804 at rotation 0 is 804 wide when turned a quarter: a padding of 402 on each side leaves it no content.
        Rig rig = new Rig();
        rig.ports.display = new EdgesShape.Display(1748, 804, 320);
        rig.ports.rotation = 1;
        same("refused:range", rig.apply("top=- bottom=- rt=402 rb=402 pad=402"), "radii and padding that fill the turned bar");
        same("refused:range", rig.apply("top=- bottom=- rt=202 rb=202 pad=202"), "a padding that leaves a turned bar less than half");
        same("applied", rig.apply("top=- bottom=- rt=201 rb=201 pad=201"), "a padding that leaves it half");
        // The same display not turned is judged the same: the rule does not depend on the rotation it is read in.
        Rig straight = new Rig();
        straight.ports.display = new EdgesShape.Display(1748, 804, 320);
        same("refused:range", straight.apply("top=- bottom=- rt=402 rb=402 pad=402"), "and at rotation 0");
        // A display taller than wide keeps its width as the short side.
        Rig tall = new Rig();
        same("refused:range", tall.apply("top=- bottom=- rt=402 rb=402 pad=402"), "a phone");
    }

    // ---- review R8: an off request is answered with d=off, the pending answer too
    private static void offAnswers(Map<String, String> golden) {
        String pendingOff = golden.get("pending-off");
        String off = golden.get("off");
        check(pendingOff != null && off != null, "the fixture has the off answers");
        for (boolean enabled : new boolean[] {true, false}) {
            Rig rig = new Rig();
            if (enabled) {
                rig.apply(ISLAND);
                rig.ports.clock += 6000;
            }
            rig.ports.answers.clear();
            rig.ports.request = "v=1 n=0a0b0c0d g=2 m=a off";
            rig.engine.run();
            same(Arrays.asList(pendingOff, off), rig.ports.answers, "the lines of an apply of off (" + (enabled ? "a slot in force" : "nothing in force") + ")");
        }
        Rig idle = new Rig();
        idle.ports.request = "v=1 n=0a0b0c0d g=2 m=c off";
        idle.engine.run();
        same(Arrays.asList(pendingOff, off), idle.ports.answers, "the lines of a check of off with nothing in force");
        Rig held = new Rig();
        held.apply(ISLAND);
        held.ports.answers.clear();
        held.ports.request = "v=1 n=0a0b0c0d g=2 m=c off";
        held.engine.run();
        same(Arrays.asList(pendingOff, "v=1 n=0a0b0c0d g=2 d=off s=lost"), held.ports.answers, "a check of off with a slot in force");
        // Everything else keeps the digest of its body.
        Rig body = new Rig();
        body.ports.request = "v=1 n=0a0b0c0d g=2 m=a " + ISLAND;
        body.engine.run();
        same("v=1 n=0a0b0c0d g=2 d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied", body.ports.answer, "a body's answer names its digest");
    }

    // ---- checklist 7: user scope
    private static void userScope() {
        Rig rig = new Rig();
        rig.ports.user = 10;
        rig.ports.request = "v=1 n=3f9a01c2 g=1 m=a " + ISLAND;
        check(!rig.engine.shouldAct(), "an instance outside the system user does not act");
        rig.engine.run();
        rig.engine.onBoot();
        rig.engine.onBootCompleted();
        rig.engine.reconcile();
        check(rig.ports.log.isEmpty() && rig.ports.answers.isEmpty(), "arms nothing and writes nothing: " + rig.ports.log);
        check(rig.ports.slots.isEmpty(), "touches no overlay");
        check(rig.store.disk.isEmpty() && rig.store.commits == 0, "touches no state");
    }

    // ---- checklist 10: reach of the permission
    private static void reach() {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        rig.ports.clock += 6000;
        rig.apply(CORNERS);
        rig.ports.clock += 6000;
        rig.apply("off");
        for (String entry : rig.ports.log) {
            if (entry.startsWith("register") || entry.startsWith("unregister")) {
                check(entry.endsWith(" edges_a") || entry.endsWith(" edges_b"), "only the two slots: " + entry);
            }
            if (entry.startsWith("commit")) {
                check(!entry.contains("edges_") || entry.matches("commit \\+(null|edges_[ab]) -(null|edges_[ab])( -edges_[ab])?"), "only the two slots: " + entry);
            }
        }
    }

    /** The answer lines of the golden fixture, by name. */
    private static Map<String, String> goldenAnswers() throws IOException {
        Map<String, String> lines = new HashMap<>();
        for (String text : Files.readAllLines(Paths.get(System.getProperty("edges.golden")), StandardCharsets.UTF_8)) {
            String[] f = text.split("\t", -1);
            if (f.length >= 7 && f[0].equals("answer")) {
                lines.put(f[1], f[6]);
            }
        }
        return lines;
    }

    // ---- review M1: the display changes its mode while a request is verified
    private static void modeChanges() {
        EdgesShape.Display shorter = new EdgesShape.Display(804, 1700, 320);
        // During the verification of an apply.
        Rig rig = new Rig();
        rig.ports.onRead = () -> rig.ports.display = shorter;
        same("applied", rig.apply(ISLAND), "a resize during the verification is not a failed shape");
        same(canonical(ISLAND), rig.durable.goodBody(), "the shape is in force");
        rig.ports.clock += 6000;
        rig.ports.display = new EdgesShape.Display(804, 1748, 320);
        rig.ports.onRead = null;
        same("applied", rig.apply(ISLAND_RIGHT), "and nothing is quarantined");
        rig.ports.clock += 6000;
        same("applied", rig.apply(ISLAND), "the body that was applied during the resize can be applied again");
        // During a check.
        Rig check = new Rig();
        check.apply(ISLAND);
        check.ports.onRead = () -> check.ports.display = shorter;
        check.send("c", ISLAND);
        same("applied", check.state(), "a check that a resize lands in is not lost");
        // A mode that does not take the body ends the apply without a quarantine.
        Rig illegal = new Rig();
        illegal.ports.onRead = () -> illegal.ports.display = new EdgesShape.Display(1668, 2420, 320);
        same("refused:range", illegal.apply(ISLAND), "a body that does not fit the mode the display changed to");
        check(illegal.ports.enabledSlot() == null, "it is rolled back");
        same(null, illegal.durable.trial(), "no trial is left");
        illegal.ports.onRead = null;
        illegal.ports.display = new EdgesShape.Display(804, 1748, 320);
        illegal.ports.clock += 6000;
        same("applied", illegal.apply(ISLAND), "and the body is not quarantined");
        // The mode changes while the commit waits for its budget.
        Rig waiting = new Rig();
        waiting.apply(ISLAND);
        waiting.ports.onSleep = () -> {
            waiting.ports.onSleep = null;
            waiting.ports.display = shorter;
        };
        same("applied", waiting.apply(ISLAND_RIGHT), "a resize during the wait for the budget");
        // Review F4: the last readings of a verification are two modes that take no island, one after the other.
        Rig racing = new Rig();
        racing.ports.perturb = observed -> observed.padding += 9;
        boolean[] armed = new boolean[1];
        long started = racing.ports.clock;
        racing.ports.onPoll = () -> {
            if (!armed[0] && racing.ports.clock >= started + 4800) {
                armed[0] = true;
                racing.ports.onRead = () -> {
                    racing.ports.display = new EdgesShape.Display(1748, 804, 320);
                    racing.ports.onRead = () -> {
                        racing.ports.display = new EdgesShape.Display(1800, 900, 320);
                        racing.ports.onRead = null;
                    };
                };
            }
        };
        same("refused:range", racing.apply(ISLAND), "a display that is changing its mode at the end of the time gives no verdict");
        check(racing.ports.enabledSlot() == null, "the candidate is rolled back");
        racing.ports.onPoll = null;
        racing.ports.perturb = null;
        racing.ports.display = new EdgesShape.Display(804, 1748, 320);
        racing.ports.clock += 6000;
        same("applied", racing.apply(ISLAND), "and the body is not quarantined: it is applied again");
        // The width goes from 804 to 805 under an overlay that is still settling: a resize, not the body's failure.
        Rig parity = new Rig();
        parity.ports.perturb = observed -> observed.padding += 9;
        parity.ports.onPoll = () -> parity.ports.display = new EdgesShape.Display(805, 1748, 320);
        same("refused:range", parity.apply(ISLAND), "a resize that does not show the shape is inconclusive");
        parity.ports.onPoll = null;
        parity.ports.perturb = null;
        parity.ports.display = new EdgesShape.Display(804, 1748, 320);
        parity.ports.clock += 6000;
        same("applied", parity.apply(ISLAND), "and does not quarantine the body");
        // The same mismatch on a display that stays in its mode is the body's failure, which is quarantined.
        Rig steady = new Rig();
        steady.ports.perturb = observed -> observed.padding += 9;
        same("error:verify", steady.apply(ISLAND), "a shape the display does not show in the mode it was built for fails");
        steady.ports.perturb = null;
        steady.ports.clock += 6000;
        same("refused:quarantined", steady.apply(ISLAND), "and is quarantined");
        // Turned displays follow the same rule.
        Rig turned = new Rig();
        turned.ports.rotation = 1;
        turned.ports.onRead = () -> turned.ports.display = shorter;
        same("applied", turned.apply(ISLAND), "a resize of a display that is turned");
    }

    // ---- boot answers and what is found at a start
    private static void boot() {
        Rig rig = new Rig();
        rig.engine.onBoot();
        same("v=1 n=boot g=- d=off s=off", rig.ports.answer, "a reset instance with no slot answers off");
        rig.apply(ISLAND);
        String digest = EdgesRequest.digest(canonical(ISLAND));
        // An update with the data kept: the state and the slot are there.
        rig.restart();
        rig.ports.boot = "boot-2";
        rig.ports.answer = "";
        rig.engine.onBoot();
        same("v=1 n=boot g=- d=" + digest + " s=applied", rig.ports.answer, "applied, with the same digest, after a boot");
        // The later broadcast does not overwrite the answer to a host request.
        String hostAnswer = "v=1 n=0000000a g=3 d=" + digest + " s=applied";
        rig.ports.answer = hostAnswer;
        rig.engine.onBootCompleted();
        same(hostAnswer, rig.ports.answer, "a boot answer never replaces a request's answer");
        rig.ports.answer = "v=1 n=boot g=- d=off s=off";
        rig.engine.onBootCompleted();
        same("v=1 n=boot g=- d=" + digest + " s=applied", rig.ports.answer, "but replaces an earlier boot answer");
        // The state names a slot that the overlay manager no longer has (a reset overlay store, an instance copied).
        rig.ports.slots.clear();
        rig.restart();
        rig.ports.answer = "";
        rig.engine.onBoot();
        same("v=1 n=boot g=- d=off s=off", rig.ports.answer, "a slot in force that is gone answers off");
        same(null, rig.durable.goodSlot(), "and the state follows");
        // The overlay manager has a slot enabled that the state does not know (state lost, or a shell enabled it).
        Rig lost = new Rig();
        lost.apply(ISLAND);
        lost.store.disk.clear();
        lost.store.cache.clear();
        lost.restart();
        lost.ports.answer = "";
        lost.engine.onBoot();
        same("v=1 n=boot g=- d=- s=lost", lost.ports.answer, "an enabled slot of unknown body is not claimed as applied");
        same("edges_a", lost.durable.goodSlot(), "it is adopted as the slot in force");
        // The next apply then commits as new and replaces it.
        lost.ports.clock += 6000;
        same("applied", lost.apply(ISLAND), "an apply over a slot of unknown body");
        same("edges_b", lost.durable.goodSlot(), "into the other slot");
        // Both slots enabled (a shell): nothing is repaired at a start, and the boot answer does not claim it applied.
        Rig both = new Rig();
        both.apply(ISLAND);
        both.ports.clock += 6000;
        both.apply(ISLAND_RIGHT);
        both.ports.outsideEnable("edges_a", true);
        both.restart();
        both.ports.answer = "";
        both.engine.onBoot();
        check(both.ports.slots.get("edges_b").enabled && both.ports.slots.get("edges_a").enabled, "a start leaves what a shell enabled alone");
        same("v=1 n=boot g=- d=- s=lost", both.ports.answer, "and says lost, not applied");
        same("edges_b", both.durable.goodSlot(), "the slot in force is still the recorded one");
        // A boot never starts a request: the apply that was asked before it is not taken by it.
        Rig asked = new Rig();
        asked.ports.request = "v=1 n=0a0b0c0d g=1 m=a " + ISLAND;
        asked.engine.onBoot();
        check(asked.ports.enabledSlot() == null && asked.ports.count("commit") == 0, "a boot broadcast starts no apply");
    }


    // ---- a boot after the machine was stopped hard

    private static final String LOST_AT_BOOT = "v=1 n=boot g=- d=- s=lost";

    /** A device with the shape in force and the machine stopped hard that lost the files of the named overlays. */
    private static Rig stopped(String... lostSlots) {
        Rig rig = new Rig();
        rig.apply(ISLAND);
        rig.hardStop(lostSlots);
        return rig;
    }

    /**
     * The overlay manager lists the shape enabled, and the record says it is in force, but the display shows none of it
     * (the overlay's files were not written back before the stop): a boot never says applied.
     */
    private static void bootAfterAHardStop() {
        Rig rig = stopped(EdgesEngine.SLOT_A);
        EdgesPorts.Slots listed = rig.ports.slots();
        check(listed.enabled(EdgesEngine.SLOT_A) && !listed.enabled(EdgesEngine.SLOT_B), "the overlay manager still lists the slot in force enabled");
        int before = rig.ports.log.size();
        long clock = rig.ports.clock;
        rig.engine.onBoot();
        same(LOST_AT_BOOT, rig.ports.answer, "a shape that the display does not show is lost at boot");
        rig.bootAnswerIsHonest("a lost shape");
        check(rig.noTransaction(before), "a boot repairs nothing: it registers, removes and commits nothing");
        same("edges_a", rig.durable.goodSlot(), "and the record is left as it was");
        // What the answer costs: the display is read once, and for no longer than a check waits.
        check(rig.ports.log.subList(before, rig.ports.log.size()).contains("check"), "the boot reads the display");
        check(rig.ports.clock - clock <= EdgesEngine.CHECK_MILLIS + FakePorts.POLL_MILLIS, "and waits for it for the bound of a check only: " + (rig.ports.clock - clock));
        // The later boot broadcast reads it again and says the same.
        rig.engine.onBootCompleted();
        same(LOST_AT_BOOT, rig.ports.answer, "the later boot broadcast says lost as well");
        // A boot that finds the shape intact answers applied for the price of one read.
        Rig intact = new Rig();
        intact.apply(ISLAND);
        intact.hardStop();
        long start = intact.ports.clock;
        intact.engine.onBoot();
        same("v=1 n=boot g=- d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied", intact.ports.answer, "an intact shape is applied at boot");
        same(1, intact.ports.count("check"), "the display is read once");
        same(start, intact.ports.clock, "and the display shows it at the first read, so nothing is waited for");
        intact.bootAnswerIsHonest("an intact shape");
    }

    /** The reads of the display that the boot answer made so far. */
    private static int reads(Rig rig) {
        return rig.ports.count("check");
    }

    /**
     * The display is read once per boot. The helper has one worker: a boot broadcast's task (the engine's boot call, then
     * its run of the key) and the job's run each wait for the task before them, so a read in the second broadcast is
     * waited for by the host's first request when that request is written after the first broadcast's run. A process that
     * has answered the boot from a read does not read again; one that has not, because its first broadcast was missed or
     * answered nothing, or that could not tell, or whose answer is gone, reads.
     */
    private static void bootReadsOncePerBoot() {
        // A lost shape, both broadcasts as the worker takes them, and the host's request written right after the first
        // broadcast's run: it waits for no read of the second.
        Rig rig = stopped(EdgesEngine.SLOT_A);
        rig.engine.onBoot();
        rig.engine.run();
        same(LOST_AT_BOOT, rig.ports.answer, "the first broadcast says lost");
        same(1, reads(rig), "after one read");
        int answered = rig.ports.answers.size();
        long written = rig.ports.clock;
        rig.ports.request = "v=1 n=0000aaaa g=9 m=a " + ISLAND;
        rig.engine.onBootCompleted();
        same(1, reads(rig), "the second broadcast reads nothing");
        rig.engine.run();
        String pending = null;
        long pendingAt = -1;
        for (int i = answered; i < rig.ports.answers.size(); i++) {
            if (rig.ports.answers.get(i).startsWith("v=1 n=0000aaaa") && rig.ports.answers.get(i).endsWith("s=pending")) {
                pending = rig.ports.answers.get(i);
                pendingAt = rig.ports.answerClocks.get(i);
                break;
            }
        }
        check(pending != null, "the request is answered pending");
        check(pendingAt - written <= 3000 - (EdgesEngine.BOOT_READ_MILLIS + FakePorts.POLL_MILLIS), "pending comes with the margin of one read to the 3 s: " + (pendingAt - written));
        same("applied", rig.state(), "and the request repairs the shape");
        // The same with a count of the reads from a boot of its own, and the intact shape.
        Rig both = new Rig();
        both.apply(ISLAND);
        both.hardStop();
        both.engine.onBoot();
        both.engine.run();
        both.engine.onBootCompleted();
        both.engine.run();
        same(1, reads(both), "an intact shape is read once for both broadcasts");
        same("v=1 n=boot g=- d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied", both.ports.answer, "and applied");
        // The first broadcast was missed: the second reads and answers.
        Rig missed = stopped(EdgesEngine.SLOT_A);
        missed.engine.onBootCompleted();
        same(1, reads(missed), "a process that missed the first broadcast reads at the second");
        same(LOST_AT_BOOT, missed.ports.answer, "and answers");
        // The first broadcast answered nothing, because the helper was not watching the key yet.
        Rig unarmed = stopped(EdgesEngine.SLOT_A);
        unarmed.engine.onBoot(false);
        same("", unarmed.ports.answer, "an unarmed first broadcast advertises nothing");
        same(0, reads(unarmed), "and reads nothing");
        unarmed.engine.onBootCompleted(true);
        same(1, reads(unarmed), "the second broadcast reads");
        same(LOST_AT_BOOT, unarmed.ports.answer, "and answers");
        // A new process between the two broadcasts has read nothing.
        Rig again = stopped(EdgesEngine.SLOT_A);
        again.engine.onBoot();
        again.restart();
        again.engine.onBootCompleted();
        same(2, reads(again), "a process that was replaced between the broadcasts reads in its own");
        // The answer the process wrote is gone (the property was cleared): it answers again, from a read.
        Rig cleared = stopped(EdgesEngine.SLOT_A);
        cleared.engine.onBoot();
        cleared.ports.answer = "";
        cleared.engine.onBootCompleted();
        same(2, reads(cleared), "a boot answer that is no longer there is made again from a read");
        same(LOST_AT_BOOT, cleared.ports.answer, "and written");
        // The first read could not tell: the second reads again, and finds the shape.
        Rig unknown = new Rig();
        unknown.apply(ISLAND);
        unknown.hardStop();
        unknown.ports.checkFails = new IllegalStateException("the display is not ready");
        unknown.engine.onBoot();
        same(LOST_AT_BOOT, unknown.ports.answer, "a read that fails says lost");
        unknown.ports.checkFails = null;
        unknown.engine.onBootCompleted();
        same(2, reads(unknown), "a read that could not tell is made again");
        same("v=1 n=boot g=- d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied", unknown.ports.answer, "and the display shows the shape");
        unknown.bootAnswerIsHonest("the second read");
    }


    /**
     * Review M2: the boot read is the worker's, and the host's first request waits for it (the host allows 3 s from the write to
     * {@code pending}). Its time is kept across the read: no observation starts after {@link EdgesEngine#BOOT_READ_MILLIS}, so the
     * read costs at most that and one observation, and a matching read that arrives after it is no {@code applied}.
     */
    private static void bootReadIsBounded() {
        // The worst case in numbers: the budget and one observation, and what is left of the host's 3 s.
        check(EdgesEngine.BOOT_READ_MILLIS == 1000, "the boot read has a budget of one second");
        // A lost shape on a display whose reads take 840 ms, and the host's request waiting behind the read.
        Rig slow = stopped(EdgesEngine.SLOT_A);
        slow.ports.observeMillis = 840;
        long written = slow.ports.clock;
        slow.ports.request = "v=1 n=0000bbbb g=9 m=a " + ISLAND;
        slow.engine.onBoot();
        long read = slow.ports.clock - written;
        same(LOST_AT_BOOT, slow.ports.answer, "a display that shows nothing of the shape is lost at boot");
        check(read <= EdgesEngine.BOOT_READ_MILLIS + 840, "the boot read ended within its budget and one observation: " + read + " ms");
        check(read < 1840, "which is " + read + " ms, not 3.7 s");
        slow.engine.run();
        long pendingAt = -1;
        for (int i = 0; i < slow.ports.answers.size(); i++) {
            if (slow.ports.answers.get(i).startsWith("v=1 n=0000bbbb") && slow.ports.answers.get(i).endsWith("s=pending")) {
                pendingAt = slow.ports.answerClocks.get(i);
            }
        }
        check(pendingAt >= 0, "the request is answered pending");
        check(pendingAt - written <= EdgesEngine.BOOT_READ_MILLIS + 840, "pending comes within the budget and one observation: " + (pendingAt - written));
        check(pendingAt - written <= 3000 - 1000, "with at least a second of the host's 3 s left: " + (pendingAt - written));
        // Codex review 5, M2: the whole boot read is inside the budget, not only the polling that follows its first calls. The read of the
        // display's mode and the registration of the check's listener are spent from it: a call that is in flight when the time runs out
        // ends the read, and no further call starts.
        long[][] costs = {{1400, 0, 840}, {600, 0, 840}, {0, 1400, 840}, {600, 600, 840}, {300, 300, 300}, {0, 0, 840}};
        for (long[] cost : costs) {
            String what = "mode read " + cost[0] + " ms, set-up " + cost[1] + " ms, observation " + cost[2] + " ms";
            Rig timed = stopped(EdgesEngine.SLOT_A);
            timed.ports.displayMillis = cost[0];
            timed.ports.setupMillis = cost[1];
            timed.ports.observeMillis = cost[2];
            long start = timed.ports.clock;
            timed.ports.request = "v=1 n=0000cccc g=9 m=a " + ISLAND;
            timed.engine.onBoot();
            long took = timed.ports.clock - start;
            long longest = Math.max(cost[0], Math.max(cost[1], cost[2]));
            same(LOST_AT_BOOT, timed.ports.answer, "a display that shows nothing of the shape is lost at boot (" + what + ")");
            check(took <= EdgesEngine.BOOT_READ_MILLIS + longest,
                    "the whole read ends within the budget and the call in flight (" + what + "): " + took + " ms");
            timed.engine.run();
            long first = -1;
            for (int i = 0; i < timed.ports.answers.size(); i++) {
                if (timed.ports.answers.get(i).startsWith("v=1 n=0000cccc") && timed.ports.answers.get(i).endsWith("s=pending")) {
                    first = timed.ports.answerClocks.get(i);
                    break;
                }
            }
            check(first >= 0 && first - start <= EdgesEngine.BOOT_READ_MILLIS + longest + FakePorts.POLL_MILLIS,
                    "the first pending is in the budget and the call in flight (" + what + "): " + (first - start) + " ms");
            check(first - start <= 3000 - 500, "with at least half a second of the host's 3 s left (" + what + "): " + (first - start) + " ms");
        }
        // A mode read that took the whole budget leaves no read to make: not applied, and the second broadcast reads.
        Rig spent = new Rig();
        spent.apply(ISLAND);
        spent.hardStop();
        spent.ports.displayMillis = 1200;
        spent.engine.onBoot();
        same(LOST_AT_BOOT, spent.ports.answer, "a mode read that took the budget leaves the shape unread: lost");
        spent.bootAnswerIsHonest("a spent budget");
        same(0, spent.ports.count("check"), "and no check was made");
        spent.ports.displayMillis = 0;
        spent.engine.onBootCompleted();
        same("v=1 n=boot g=- d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied", spent.ports.answer, "the next broadcast reads and finds the shape");
        // The shape is intact but the display answered after the time: no applied, and the next broadcast reads again.
        Rig late = new Rig();
        late.apply(ISLAND);
        late.hardStop();
        late.ports.observeMillis = 3250;
        late.engine.onBoot();
        same(LOST_AT_BOOT, late.ports.answer, "a matching read that arrived after the time is no applied");
        late.bootAnswerIsHonest("a late read");
        late.ports.observeMillis = 0;
        late.engine.onBootCompleted();
        same(2, reads(late), "the answer was not made from a read that could tell, so the second broadcast reads");
        same("v=1 n=boot g=- d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied", late.ports.answer, "and finds the shape");
        // A read that ends within the time is the shape, however slow.
        Rig close = new Rig();
        close.apply(ISLAND);
        close.hardStop();
        close.ports.observeMillis = 999;
        close.engine.onBoot();
        same("v=1 n=boot g=- d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied", close.ports.answer, "a read that ends in time is the shape");
    }

    /**
     * Review M3: the flat body (no cutout, no radius, no padding) is what a display shows with no overlay at all. A hard stop that
     * empties the files of its slot leaves the slot enabled and the display as it was, so the boot says applied, which is true of
     * the display; the invariant compares the display with the shape of the body the answer names, not the files. The empty slot
     * left enabled cannot show a wrong shape later: it adds nothing to the display, a request for another body goes to the other
     * slot and disables it, and a rollback onto it is the flat shape the record says.
     */
    private static void flatBodyOverEmptyFiles() {
        String flatDigest = EdgesRequest.digest(canonical(Rig.FLAT));
        Rig rig = new Rig();
        same("applied", rig.apply(Rig.FLAT), "the flat body is applied");
        String held = rig.durable.goodSlot();
        rig.hardStop(held);
        check(rig.ports.slots().enabled(held) && rig.ports.slots.get(held).empty, "the slot is enabled and its files are empty");
        rig.engine.onBoot();
        same("v=1 n=boot g=- d=" + flatDigest + " s=applied", rig.ports.answer, "the boot answers applied, which is true of the display");
        rig.bootAnswerIsHonest("the flat body over empty files");
        // The invariant passes for the right reason: it looks at the display. The same answer over a display that shows a corner fails it.
        rig.ports.perturb = observed -> {
            observed.radius[0] = 40;
            observed.center[0] = new int[] {40, 40};
        };
        boolean caught = false;
        try {
            rig.bootAnswerIsHonest("a stray corner");
        } catch (AssertionError expected) {
            caught = true;
        }
        check(caught, "an applied answer for the flat body fails the oracle when the display shows a corner");
        rig.ports.perturb = null;
        // The boot read throws: lost. Two requests for the same body then answer applied and commit nothing, the empty slot stays
        // enabled, and the display is the flat shape.
        Rig thrown = new Rig();
        thrown.apply(Rig.FLAT);
        String slot = thrown.durable.goodSlot();
        thrown.hardStop(slot);
        thrown.ports.checkFails = new IllegalStateException("the display is not ready");
        thrown.engine.onBoot();
        same(LOST_AT_BOOT, thrown.ports.answer, "a boot read that throws says lost");
        thrown.ports.checkFails = null;
        int commits = thrown.ports.commitTimes.size();
        same("applied", thrown.apply(Rig.FLAT), "the first request for the flat body");
        same("applied", thrown.apply(Rig.FLAT), "and the second");
        same(commits, thrown.ports.commitTimes.size(), "neither commits");
        check(thrown.ports.slots().enabled(slot) && thrown.ports.slots.get(slot).empty, "the slot with the empty files is still enabled");
        check(EdgesVerifier.mismatch(thrown.shapeOf(Rig.FLAT), thrown.ports.displayNow()) == null, "and the display shows the flat shape");
        // A failed verification of another body rolls back onto the empty slot: the display is still the flat shape the record says, and
        // the rollback's own read of it (the record says flat only when the display shows it) finds it so. The trial fails by what the
        // display shows while its slot is on, not by a verdict that would fail every read.
        final String trialSlot = slot.equals(EdgesEngine.SLOT_A) ? EdgesEngine.SLOT_B : EdgesEngine.SLOT_A;
        thrown.ports.perturb = observed -> {
            FakePorts.FakeSlot candidate = thrown.ports.slots.get(trialSlot);
            if (candidate != null && candidate.enabled) {
                observed.padding += 9;
            }
        };
        thrown.later(6000);
        same("error:verify", thrown.apply(Rig.ISLAND), "another body that does not verify");
        check(thrown.ports.enabledSlot().equals(slot), "the rollback is onto the slot with the empty files");
        check(EdgesVerifier.mismatch(thrown.shapeOf(Rig.FLAT), thrown.ports.displayNow()) == null, "which shows the flat shape");
        same(canonical(Rig.FLAT), thrown.durable.goodBody(), "and the record says the flat body");
        // A body that verifies goes to the other slot and the empty one is disabled: the display is that body's shape.
        thrown.ports.perturb = null;
        thrown.later(6000);
        same("applied", thrown.apply(Rig.ISLAND_RIGHT), "another body that verifies");
        check(!thrown.ports.slots().enabled(slot) && !slot.equals(thrown.ports.enabledSlot()), "it is in the other slot, and the empty one is disabled");
        check(EdgesVerifier.mismatch(thrown.shapeOf(Rig.ISLAND_RIGHT), thrown.ports.displayNow()) == null, "the display shows its shape");
        thrown.invariants("a flat body over empty files", true);
    }

    /**
     * Codex review 5, M3: a rollback onto a flat body is recorded as restored only when the display shows the flat shape. An overlay
     * with empty files adds nothing, so the display shows what lies under it, which is the flat shape only when nothing else
     * does: a corner emulation of the image that is enabled at a lower priority shows through it, and through nothing but an
     * intact flat overlay it is hidden. The order: the flat shape is in force, a non-flat body is on trial in the other slot, the
     * emulation is enabled while that body is shown, and the trial fails.
     */
    private static void flatRollbackIsVerified() {
        String flatBody = canonical(Rig.FLAT);
        for (boolean crashed : new boolean[] {false, true}) {
            for (boolean empty : new boolean[] {false, true}) {
                String what = (empty ? "empty" : "intact") + " flat files, rollback " + (crashed ? "finished by a restart" : "in the request");
                Rig rig = new Rig();
                same("applied", rig.apply(Rig.FLAT), "the flat body is applied (" + what + ")");
                String flat = rig.durable.goodSlot();
                String trialSlot = flat.equals(EdgesEngine.SLOT_A) ? EdgesEngine.SLOT_B : EdgesEngine.SLOT_A;
                if (empty) {
                    rig.hardStop(flat);
                }
                rig.later(6000);
                // The non-flat body does not verify (its padding is not what it asked for) while it is the slot that is on, and the
                // image's emulation appears at the first wait of its verification.
                rig.ports.perturb = observed -> {
                    FakePorts.FakeSlot candidate = rig.ports.slots.get(trialSlot);
                    if (candidate != null && candidate.enabled) {
                        observed.padding += 9;
                    }
                };
                rig.ports.onPoll = () -> rig.ports.emulation = rig.shapeOf(Rig.CORNERS);
                if (crashed) {
                    rig.ports.crashAfter = "commit";
                    rig.ports.crashOccurrence = 2;
                    check(rig.sendKilled("a", Rig.ISLAND), "the process is stopped right after the rollback's commit (" + what + ")");
                    rig.ports.crashAfter = null;
                    rig.restart();
                    rig.engine.reconcile();
                    rig.cold = false;
                } else {
                    same("error:verify", rig.apply(Rig.ISLAND), "the non-flat body failed its trial (" + what + ")");
                }
                rig.ports.perturb = null;
                rig.ports.onPoll = null;
                check(rig.ports.slots().enabled(flat) && !rig.ports.slots().enabled(trialSlot), "the flat slot is back and the trial's is off (" + what + ")");
                boolean shows = EdgesVerifier.mismatch(rig.shapeOf(Rig.FLAT), rig.ports.displayNow()) == null;
                same(!empty, shows, "the display shows the flat shape only through intact files (" + what + ")");
                if (empty) {
                    check(!flatBody.equals(rig.durable.goodBody()), "the flat body is not recorded as in force over a display that does not show it (" + what + ")");
                    rig.send("c", Rig.FLAT);
                    same("lost", rig.state(), "a check of the flat body says lost (" + what + ")");
                } else {
                    same(flatBody, rig.durable.goodBody(), "the flat body is recorded as restored (" + what + ")");
                    rig.send("c", Rig.FLAT);
                    same("applied", rig.state(), "a check of the flat body says applied (" + what + ")");
                }
                // The flat body asked for again is shown in the end: kept when it holds, installed in the other slot when it does not.
                rig.later(6000);
                same("applied", rig.apply(Rig.FLAT), "the flat body applied again (" + what + ")");
                check(EdgesVerifier.mismatch(rig.shapeOf(Rig.FLAT), rig.ports.displayNow()) == null, "and the display shows the flat shape (" + what + ")");
                same(flatBody, rig.durable.goodBody(), "recorded as in force (" + what + ")");
                rig.invariants("a flat rollback, " + what, true);
            }
        }
    }

    /** The same disagreements by the other ways a display can differ from the record. */
    private static void bootDisagreements() {
        // The shape of the other body: the slot in force carries a body that is not the recorded one.
        Rig other = new Rig();
        other.apply(ISLAND);
        other.ports.slots.get(EdgesEngine.SLOT_A).shape = other.shapeOf(ISLAND_RIGHT);
        other.hardStop();
        other.engine.onBoot();
        same(LOST_AT_BOOT, other.ports.answer, "an overlay of another body is lost at boot");
        // The slot in force holds the files of its earlier registration: the listing, the record and the slot are as they were,
        // and the display shows the earlier body's shape. The oracle judges the answered digest's body, so an answer of applied
        // here would fail it.
        Rig stale = new Rig();
        stale.apply(ISLAND);
        stale.later(6000);
        stale.apply(ISLAND_RIGHT);
        stale.later(6000);
        stale.apply(CORNERS);
        same("edges_a", stale.durable.goodSlot(), "the slot of the first shape holds the third");
        stale.hardStop(new String[0], new String[] {EdgesEngine.SLOT_A});
        check(!EdgesRequest.digest(canonical(CORNERS)).equals(EdgesRequest.digest(canonical(ISLAND))), "the bodies differ");
        stale.engine.onBoot();
        same(LOST_AT_BOOT, stale.ports.answer, "an overlay with the files of an earlier body is lost at boot");
        stale.bootAnswerIsHonest("a stale overlay");
        // The oracle itself: an applied answer for the body the display does not show fails, and one for the body it shows does not.
        stale.ports.answer = "v=1 n=boot g=- d=" + EdgesRequest.digest(canonical(CORNERS)) + " s=applied";
        boolean judged = false;
        try {
            stale.bootAnswerIsHonest("an applied answer that is false");
        } catch (AssertionError expected) {
            judged = true;
        }
        check(judged, "the oracle fails an applied answer for a body the display does not show");
        stale.ports.answer = "v=1 n=boot g=- d=" + EdgesRequest.digest(canonical(ISLAND)) + " s=applied";
        stale.bootAnswerIsHonest("an applied answer for the shape the display shows");
        // Only the cutout is shown: the corners of the shape are missing.
        Rig cutoutOnly = stopped();
        cutoutOnly.ports.perturb = observed -> {
            Arrays.fill(observed.radius, 0);
            for (int corner = 0; corner < 4; corner++) {
                observed.center[corner] = new int[] {0, 0};
            }
            observed.padding = 0;
        };
        cutoutOnly.engine.onBoot();
        same(LOST_AT_BOOT, cutoutOnly.ports.answer, "a display with the cutout and no corners is lost at boot");
        // Only the corners are shown: the cutout is missing.
        Rig cornersOnly = stopped();
        cornersOnly.ports.perturb = observed -> {
            for (int edge = 0; edge < 4; edge++) {
                observed.bounds[edge] = null;
            }
            observed.insets = new int[4];
        };
        cornersOnly.engine.onBoot();
        same(LOST_AT_BOOT, cornersOnly.ports.answer, "a display with the corners and no cutout is lost at boot");
        // A display that cannot be read: nothing is claimed, and the exception does not leave the boot broadcast.
        Rig unreadable = stopped();
        unreadable.ports.checkFails = new IllegalStateException("the display is gone");
        unreadable.engine.onBoot();
        same(LOST_AT_BOOT, unreadable.ports.answer, "a display that cannot be read is lost at boot");
        unreadable.engine.onBootCompleted();
        same(LOST_AT_BOOT, unreadable.ports.answer, "and at the later broadcast");
        // A read that cannot tell, because the display changed its mode under it: the boot has no refused:range, and
        // never says applied.
        Rig inconclusive = stopped();
        inconclusive.ports.perturb = observed -> observed.padding += 9;
        inconclusive.ports.onPoll = () -> inconclusive.ports.display = new EdgesShape.Display(805, 1748, 320);
        inconclusive.engine.onBoot();
        same(LOST_AT_BOOT, inconclusive.ports.answer, "a verdict that cannot be reached is lost at boot");
        // A display whose mode the shape cannot be built for now.
        Rig small = stopped();
        small.ports.display = new EdgesShape.Display(200, 400, 320);
        check(!EdgesShape.legal(EdgesRequest.parse("v=1 n=00000000 g=1 m=a " + ISLAND).body, small.ports.display),
                "the body is not legal in the small display");
        small.engine.onBoot();
        same(LOST_AT_BOOT, small.ports.answer, "a shape the display's mode cannot carry is lost at boot");
        // The answers that do not depend on the display are as before: nothing enabled is off.
        Rig off = new Rig();
        off.apply(ISLAND);
        off.apply("off");
        off.hardStop();
        off.engine.onBoot();
        same("v=1 n=boot g=- d=off s=off", off.ports.answer, "off after a hard stop is off");
    }

    /**
     * The first request after a boot that said lost: the same body is put in force on the other slot, the slot whose
     * files were lost is disabled by the commit that does it, and the next change that needs that slot removes it
     * before it registers it again: it is never left enabled and never kept listed with empty files.
     */
    private static void repairAfterAHardStop() {
        Rig rig = stopped(EdgesEngine.SLOT_A);
        rig.engine.onBoot();
        same(LOST_AT_BOOT, rig.ports.answer, "lost at boot");
        // A check says the same, and changes nothing.
        rig.send("c", ISLAND);
        same("lost", rig.state(), "a check after the boot is lost");
        same("applied", rig.apply(ISLAND), "the same request after the boot puts the shape in force again");
        same("edges_b", rig.durable.goodSlot(), "on the other slot");
        EdgesPorts.Slots slots = rig.ports.slots();
        check(!slots.enabled(EdgesEngine.SLOT_A) && slots.enabled(EdgesEngine.SLOT_B), "the slot with the lost files is disabled by the repair");
        check(rig.ports.slots.get(EdgesEngine.SLOT_A).empty, "it is still registered, with empty files, but not enabled");
        rig.send("c", ISLAND);
        same("applied", rig.state(), "and a check agrees with the display");
        // The next change that needs the slot removes it first and registers it afresh.
        rig.later(6000);
        same("applied", rig.apply(ISLAND_RIGHT), "a further shape");
        same("edges_a", rig.durable.goodSlot(), "goes into the slot whose files were lost");
        check(!rig.ports.slots.get(EdgesEngine.SLOT_A).empty && rig.ports.slots.get(EdgesEngine.SLOT_A).enabled, "which is a new overlay with its files");
        check(rig.ports.log.contains("unregister edges_a"), "after the one with empty files was removed");
        rig.invariants("a repair after a hard stop", true);
        // A hard stop that loses the files of both slots, the one in force and the one that is not: the same.
        Rig both = new Rig();
        both.apply(ISLAND);
        both.later(6000);
        both.apply(ISLAND_RIGHT);
        both.hardStop(EdgesEngine.SLOT_A, EdgesEngine.SLOT_B);
        both.engine.onBoot();
        same(LOST_AT_BOOT, both.ports.answer, "both overlays lost");
        same("applied", both.apply(ISLAND_RIGHT), "is put right by the next request");
        both.invariants("both slots lost", true);
    }

    // ---- a run that dies is woken for

    private static int indexOf(java.util.List<String> log, String prefix, String contains) {
        for (int i = 0; i < log.size(); i++) {
            if (log.get(i).startsWith(prefix) && log.get(i).contains(contains)) {
                return i;
            }
        }
        return -1;
    }

    /**
     * A run arms a wake before it takes anything and takes it back when it has ended, so that a process that dies in the
     * run is not left with a request pending until a boot: the wake is armed before `pending` and the first commit, and
     * is gone after the final answer; a bare notification and a wake-up arm and take it back as well.
     */
    private static void recoveryWake() {
        Rig rig = new Rig();
        same(-1L, rig.ports.recoveryAt, "no wake before a run");
        // The run settles what a crash left itself (a reconcile of its own is nested in it and asks for nothing more).
        rig.cold = false;
        rig.send("a", ISLAND);
        same("applied", rig.state(), "the apply");
        java.util.List<String> log = rig.ports.log;
        int armed = indexOf(log, "armRecovery", "");
        int pending = indexOf(log, "answer", "s=pending");
        int commit = indexOf(log, "commit", "");
        int finalAnswer = indexOf(log, "answer", "s=applied");
        int disarmed = indexOf(log, "disarmRecovery", "");
        check(armed >= 0 && armed < pending && pending < commit && commit < finalAnswer && finalAnswer < disarmed,
                "the wake is armed before `pending` and the first commit and taken back after the final answer: " + log);
        same("armRecovery " + EdgesEngine.RECOVERY_MILLIS, log.get(armed), "the wake is asked for after the stated time");
        same(-1L, rig.ports.recoveryAt, "a run that ended has taken its wake back");
        same(1, rig.ports.recoveryArms, "one wake for one run");
        // A notification that changes nothing, and a wake-up, are runs too.
        rig.engine.run();
        same(-1L, rig.ports.recoveryAt, "a bare notification has taken its wake back");
        rig.engine.wake();
        same(-1L, rig.ports.recoveryAt, "a wake-up has taken its wake back");
        same(rig.ports.recoveryArms, rig.ports.recoveryDisarms, "every wake asked for was taken back");
        rig.invariants("a run's wake", true);
        // Another user's process arms nothing.
        Rig other = new Rig();
        other.ports.user = 10;
        other.ports.request = "v=1 n=00000001 g=1 m=a " + ISLAND;
        other.engine.run();
        same(0, other.ports.recoveryArms, "a process outside the system user arms no wake");
    }

    /**
     * The process that took a request dies and the scheduler does not start it again: the wake the run armed is the only thing
     * that starts the next, and it ends the request. Killed right after `pending` the request is taken as it was and applied;
     * killed in its trial the shape that was in force is back and the body is quarantined, as with a restart by the scheduler.
     */
    private static void deathWithoutTheSchedulersRestart() {
        String[] kills = {"answer", "commit"};
        String[] finals = {"applied", "refused:quarantined"};
        for (int k = 0; k < kills.length; k++) {
            Rig rig = new Rig();
            same("applied", rig.apply(ISLAND), "the shape in force before");
            rig.later(6000);
            Killer killer = rig.killer();
            killer.killOn = kills[k];
            check(rig.sendKilled("a", ISLAND_RIGHT), "the process was killed on " + kills[k]);
            String line = rig.ports.request;
            long armed = rig.ports.recoveryAt;
            check(armed >= 0, "a wake is armed when the process died on " + kills[k] + ": " + rig.ports.answer);
            same(rig.ports.recoveryArmedAt + EdgesEngine.RECOVERY_MILLIS, armed, "the wake is due after the stated time");
            check(rig.ports.answer.endsWith("s=pending"), "the request is pending when the process died: " + rig.ports.answer);
            rig.restart();
            rig.ports.clock = armed;
            rig.engine.wake();
            check(rig.ports.answer.contains("n=" + line.substring(line.indexOf("n=") + 2, line.indexOf(" g="))),
                    "the answer is the request's: " + rig.ports.answer);
            same(finals[k], rig.state(), "the wake ends the request that the dead process took (killed on " + kills[k] + ")");
            same(-1L, rig.ports.recoveryAt, "and takes its wake back");
            rig.mayBeQuarantined.add(canonical(ISLAND_RIGHT));
            rig.invariants("a death without the scheduler's restart", true);
            if (k == 1) {
                same(canonical(ISLAND), rig.durable.goodBody(), "the shape that was in force is back");
                check(rig.quarantined(ISLAND_RIGHT), "the body whose trial was interrupted is quarantined");
            } else {
                same(canonical(ISLAND_RIGHT), rig.durable.goodBody(), "the shape that was asked for is in force");
            }
        }
    }

    public static void main(String[] args) throws IOException {
        answeredId();
        recoveryWake();
        deathWithoutTheSchedulersRestart();
        checks();
        checkKeepsTheRecord();
        slotsPlan();
        verification();
        modeChanges();
        room();
        roomTurned();
        budgetAndChurn();
        quarantine();
        quarantineKeys();
        answeredAcrossBoot();
        offSupersedes();
        driftIsNotRepaired();
        offAnswers(goldenAnswers());
        userScope();
        boot();
        bootAfterAHardStop();
        bootDisagreements();
        flatBodyOverEmptyFiles();
        flatRollbackIsVerified();
        bootReadsOncePerBoot();
        bootReadIsBounded();
        repairAfterAHardStop();
        reach();
        System.out.println(checks + " checks");
        System.out.println("PASS");
    }
}
