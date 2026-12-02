// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.util.ArrayList;
import java.util.List;
import java.util.Random;

/**
 * A bounded model test: fixed-seed random traces of everything that can happen to the helper, with the invariants of
 * {@link Rig} held after every event. The events are requests (apply, off, check), a verifier that fails, changes
 * mode, changes density or flips the parity of the width, an overlay manager that refuses a commit, a registration or a
 * removal once, a process killed after any of its effects, a write of the state that fails (once, for good, or with the
 * file already replaced), time passing, a reboot, a notification with nothing new, a notification with the request or
 * the answer cleared, another client changing the slots, and a new image. A reboot can follow a hard stop of the
 * machine that lost the files of the overlays the overlay manager still lists. A commit takes 150 ms.
 *
 * <p>After the last event the faults are healed, the process restarted and the clock moved past the window as often as
 * the helper asks to be woken; then nothing is owed and no unverified shape is left enabled.
 *
 * <p>An invariant that a failed write followed by a kill breaks is not asserted for the boot in which it happened (the
 * ledger is best effort across a kill of the helper, see {@link Rig#lossyBoots}); every other invariant is.
 */
public final class EdgesModelTest {
    private static final int TRACES = 5000;
    private static final int STEPS = 35;
    private static final long SEED = 0x6B65726E6172L;
    private static final long WINDOW = EdgesState.CHURN_WINDOW_MILLIS;
    private static final EdgesShape.Display BASE = new EdgesShape.Display(804, 1748, 320);
    private static final EdgesShape.Display PARITY = new EdgesShape.Display(805, 1748, 320);
    private static final EdgesShape.Display OTHER = new EdgesShape.Display(1748, 804, 320);

    private static int checks;
    private static long events;
    private static long kills;
    private static long reboots;
    private static long hardStops;
    private static long lostAtBoot;
    private static long staleAtBoot;
    private static long adoptedBoots;
    private static long unwrittenTakeovers;
    private static long toldBoots;
    private static long wakeRestarts;

    private static String body(int i) {
        return "top=" + (i % 60) + ",28,189,73 bottom=322,68 rt=" + (100 + i / 60) + " rb=124 pad=37";
    }

    private static final String[] BODIES = {Rig.ISLAND, Rig.ISLAND_RIGHT, Rig.CORNERS, Rig.FLAT, body(7), body(61)};

    /**
     * What the host states at a boot that has the overlay manager's step: the shapes of the bodies above (at the display's size, which a
     * trace may have changed since), a value that tells no shape, and values that are refused.
     */
    private static final String[] BOOT_VALUES = {"", "1/804x1748/0,28,189,73/322,68/124/124/37", "1/804x1748/3,28,189,73/322,68/124/124/37",
        "1/804x1748/-/-/64/64/19", "1/804x1748/-/-/0/0/0", "garbage", "1/805x1748/-/-/0/0/0"};

    private static final long[] TIMES = {1000, 5000, 6000, 120000, WINDOW - 1, WINDOW + 1, 12 * 60000};

    /** One trace: a device, a random source and what the model remembers of it. */
    private static final class Trace {
        final Rig rig = new Rig();
        final Random random;
        /** Decides the hard stops alone, so that the events of the other traces are the same with or without them. */
        final Random stops;
        /** Decides alone whether a killed process is started again by the scheduler or only by its wake. */
        final Random deaths;
        /** Decides alone whether a boot has the overlay manager's step, and what it is told. */
        final Random told;
        final Killer killer;
        final List<String> history = new ArrayList<>();
        final String name;
        int bootNumber = 1;
        int imageNumber = 1;
        /** A write failed in this boot: a kill from now on may lose a charge. */
        boolean failureSeen;
        /** The log index after an off that was answered off: from there no shape may be enabled until a request or a client does. */
        int offAt = -1;
        /** What the next apply's verifier is made to do. */
        String script;
        boolean killedNow;

        Trace(int index) {
            this.name = "trace " + index;
            this.random = new Random(SEED + index * 7919L);
            this.stops = new Random(SEED ^ (index * 104729L + 1));
            this.deaths = new Random(SEED ^ (index * 1299709L + 3));
            this.told = new Random(SEED ^ (index * 15485863L + 5));
            rig.ports.commitLatency = 150;
            killer = rig.killer();
        }

        String when() {
            return name + " step " + history.size() + " [" + String.join(", ", history) + "]";
        }

        void say(String event) {
            history.add(event);
            events++;
        }

        void check(boolean condition, String what) {
            checks++;
            if (!condition) {
                throw new AssertionError(when() + ": " + what);
            }
        }

        // ---- the operations a kill can land in

        /**
         * Runs an operation of the process; a kill ends it, and the next process starts, reconciles and takes the request,
         * and may be killed in turn.
         */
        boolean operation(Runnable work) {
            killedNow = false;
            // A write that fails (it may have been armed before a reboot) leaves a request unanswered on purpose: the host times out.
            final boolean faulty = failureSeen || storeFaultArmed();
            if (storeFaultArmed()) {
                noteTheOpenRequest();
            }
            Runnable next = work;
            for (int attempt = 0; attempt < 6; attempt++) {
                try {
                    next.run();
                    return killedNow;
                } catch (FakePorts.Crash crash) {
                    killedNow = true;
                    kills++;
                    killer.killAfter = 0;
                    killer.killOn = null;
                    if (failureSeen) {
                        rig.lossyBoots.add(rig.ports.boot);
                    }
                    noteTheOpenRequest();
                    clearScripts();
                    final long armed = rig.ports.recoveryAt;
                    final boolean open = requestIsOpen();
                    final boolean viaWake = deaths.nextBoolean();
                    if (open && !faulty) {
                        check(armed >= 0, "a request left open by a death has a wake armed: " + rig.ports.answer);
                        check(armed == rig.ports.recoveryArmedAt + EdgesEngine.RECOVERY_MILLIS, "the wake is due after the stated time");
                    }
                    rig.restart();
                    rig.ports.clock += random.nextInt(2000);
                    if (viaWake && armed >= 0) {
                        // The scheduler starts nothing: the wake that the dead run armed is the next process, when it is due.
                        say("the scheduler does not start the helper again, its wake does");
                        wakeRestarts++;
                        rig.ports.clock = Math.max(rig.ports.clock, armed);
                        final boolean mustEnd = open && !faulty && !storeFaultArmed();
                        next = () -> {
                            rig.engine.wake();
                            rig.cold = false;
                            check(!mustEnd || !requestIsOpen(), "the wake ends the request the dead process took: " + rig.ports.answer);
                        };
                    } else {
                        next = () -> {
                            rig.cold = false;
                            rig.engine.run();
                        };
                    }
                }
            }
            throw new AssertionError(when() + ": the process is killed six times over");
        }

        /**
         * The request the key holds is the one a process that was killed may have been trying, or its successor takes
         * again: a trial of its body that the kill interrupted may be quarantined.
         */
        void noteTheOpenRequest() {
            String line = rig.ports.request;
            if (line == null || line.isEmpty()) {
                return;
            }
            EdgesRequest.Parsed parsed = EdgesRequest.parse(line);
            if (parsed.error == null && parsed.mode == 'a' && !parsed.isOff()) {
                rig.mayBeQuarantined.add(parsed.canonical());
            }
        }

        /** Whether the key holds a request that has no final answer yet. */
        boolean requestIsOpen() {
            String line = rig.ports.request;
            if (line == null || line.isEmpty()) {
                return false;
            }
            EdgesRequest.Parsed parsed = EdgesRequest.parse(line);
            if (parsed.error != null) {
                return false;
            }
            for (String answer : rig.ports.answers) {
                if (answer.contains("n=" + parsed.id + " ") && !answer.endsWith("s=pending")) {
                    return false;
                }
            }
            return true;
        }

        boolean storeFaultArmed() {
            return rig.store.failCommit != 0 || rig.store.failFromCommit != 0 || rig.store.failAfterRename != 0;
        }

        void clearScripts() {
            rig.ports.forcedMismatch = null;
            rig.ports.perturb = null;
            rig.ports.onPoll = null;
            rig.ports.display = BASE;
            script = null;
        }

        void arm(String how) {
            script = how;
            switch (how) {
                case "verify-fails":
                    rig.ports.forcedMismatch = "no";
                    break;
                case "mode-changing":
                    rig.ports.onPoll = new Runnable() {
                        private boolean flip;

                        @Override
                        public void run() {
                            flip = !flip;
                            rig.ports.display = flip ? OTHER : BASE;
                        }
                    };
                    break;
                case "parity-flip":
                    rig.ports.perturb = observed -> observed.padding += 9;
                    rig.ports.onPoll = () -> rig.ports.display = PARITY;
                    break;
                case "density":
                    rig.ports.onPoll = () -> rig.ports.display = new EdgesShape.Display(804, 1748, 400);
                    break;
                case "resize":
                    rig.ports.onPoll = new Runnable() {
                        private int polls;

                        @Override
                        public void run() {
                            rig.ports.display = ++polls < 3 ? OTHER : BASE;
                        }
                    };
                    break;
                default:
                    throw new AssertionError(how);
            }
        }

        // ---- the events

        void request(String mode, String body, String event) {
            if (!mode.equals("c")) {
                offAt = -1;
            }
            boolean real = !body.equals("off");
            if (real && script != null && (script.equals("verify-fails") || script.equals("density") || script.equals("resize"))) {
                // A failed verification quarantines; a density change or a resize may be judged either way.
                rig.mayBeQuarantined.add(Rig.canonical(body));
            }
            if (real && storeFaultArmed()) {
                // A trial whose end could not be written is found by the next settling as one that was interrupted.
                rig.mayBeQuarantined.add(Rig.canonical(body));
            }
            say(event);
            String[] id = new String[1];
            boolean killed = operation(() -> id[0] = rig.send(mode, body));
            clearScripts();
            // No answer at all is a request that was not served: the takeover of the boot's step could not be written, which a faulty store does.
            if (!killed && body.equals("off") && rig.ports.answer.contains("n=" + id[0] + " ") && rig.state().equals("off")) {
                offAt = rig.ports.log.size();
            }
        }

        void apply() {
            request("a", BODIES[random.nextInt(BODIES.length)], "apply");
        }

        void off() {
            request("a", "off", "off");
        }

        void check() {
            request("c", BODIES[random.nextInt(BODIES.length)], "check");
        }

        void scripted() {
            String[] kinds = {"verify-fails", "mode-changing", "parity-flip", "density", "resize"};
            String kind = kinds[random.nextInt(kinds.length)];
            arm(kind);
            request("a", BODIES[random.nextInt(BODIES.length)], "apply with " + kind);
        }

        void refuses() {
            FakePorts ports = rig.ports;
            switch (random.nextInt(3)) {
                case 0:
                    ports.failCommitNumber = ports.commitAttempts() + 1 + random.nextInt(2);
                    say("the overlay manager refuses a commit");
                    break;
                case 1:
                    ports.failRegisterNumber = ports.registerAttempts() + 1;
                    say("the overlay manager refuses a registration");
                    break;
                default:
                    ports.failUnregisterNumber = ports.unregisterAttempts() + 1;
                    say("the overlay manager refuses a removal");
                    break;
            }
        }

        void killAfterAnEffect() {
            killer.killAfter = killer.effects + 1 + random.nextInt(6);
            say("a kill after effect " + (killer.killAfter - killer.effects));
        }

        void writeFails() {
            MemoryStore store = rig.store;
            switch (random.nextInt(3)) {
                case 0:
                    store.failCommit = store.commits + 1 + random.nextInt(3);
                    say("a write fails once");
                    break;
                case 1:
                    store.failFromCommit = store.commits + 1;
                    say("writes fail for good");
                    break;
                default:
                    store.failAfterRename = store.commits + 1 + random.nextInt(2);
                    store.killOnAmbiguous = random.nextInt(4) == 0;
                    say("a write fails with the file replaced" + (store.killOnAmbiguous ? " and the process dies" : ""));
                    break;
            }
            failureSeen = true;
        }

        void heal() {
            MemoryStore store = rig.store;
            store.failCommit = 0;
            store.failFromCommit = 0;
            store.failAfterRename = 0;
            store.killOnAmbiguous = false;
            rig.ports.failCommitNumber = 0;
            rig.ports.failRegisterNumber = 0;
            rig.ports.failUnregisterNumber = 0;
            killer.killAfter = 0;
            clearScripts();
        }

        void healed() {
            heal();
            say("the faults heal");
        }

        void time() {
            long millis = TIMES[random.nextInt(TIMES.length)];
            rig.ports.clock += millis;
            say("time passes " + millis);
        }

        void reboot() {
            bootNumber++;
            rig.ports.boot = "boot-" + bootNumber;
            rig.ports.request = null;
            rig.ports.answer = "";
            boolean image = random.nextInt(6) == 0;
            if (image) {
                rig.ports.fingerprint = "fingerprint-" + (++imageNumber);
            }
            // A hard stop: the overlays that are listed lose their files, or hold the files of their earlier registration.
            List<String> lost = new ArrayList<>();
            List<String> stale = new ArrayList<>();
            if (stops.nextInt(3) == 0) {
                for (String name : new String[] {EdgesEngine.SLOT_A, EdgesEngine.SLOT_B}) {
                    if (rig.ports.slots.containsKey(name) && stops.nextBoolean()) {
                        if (stops.nextInt(3) == 0) {
                            rig.ports.revertFiles(name);
                            stale.add(name);
                        } else {
                            rig.ports.loseFiles(name);
                            lost.add(name);
                        }
                    }
                }
            }
            say("reboot" + (image ? " into a new image" : "") + (lost.isEmpty() ? "" : " after a hard stop that lost " + lost)
                    + (stale.isEmpty() ? "" : " and left the earlier files of " + stale));
            reboots++;
            hardStops += lost.isEmpty() && stale.isEmpty() ? 0 : 1;
            failureSeen = rig.store.failFromCommit != 0;
            rig.restart();
            rig.ports.clock += random.nextInt(1000);
            // A third of the boots have the overlay manager's step, which runs before the helper and counts for nothing in its budget.
            String value = told.nextInt(3) == 0 ? BOOT_VALUES[told.nextInt(BOOT_VALUES.length)] : null;
            final boolean faulty = failureSeen || storeFaultArmed() || rig.store.failWhenKey != null || rig.store.unreadable;
            if (value != null) {
                rig.ports.frameworkBoot(value);
                String canonical = EdgesBoot.canonical(value);
                if (canonical != null) {
                    rig.sentBodies.put(EdgesRequest.digest(canonical), canonical);
                }
                toldBoots++;
                if (faulty) {
                    // The record cannot follow what the overlay manager did while writes fail: slots that the record does not name
                    // are what an outside change leaves, and the invariants about them are not held for the rest of the trace.
                    rig.outsideTouched = true;
                    // And a rollback of a trial that the step enabled is a commit that is charged in memory only, at the time it began.
                    rig.lossyBoots.add(rig.ports.boot);
                }
                say("the overlay manager is told <" + value + "> and says " + rig.ports.bootResult);
            } else {
                rig.ports.bootValue = "";
                rig.ports.bootResult = "";
            }
            int registered = rig.ports.count("register");
            int committed = rig.ports.count("commit");
            operation(() -> rig.engine.onBoot());
            check(rig.ports.count("register") == registered, "the boot registers nothing: it applies no request");
            if (value != null && !faulty) {
                String result = rig.ports.bootResult;
                check(rig.durable.adoptedBoot() != null && rig.durable.adoptedBoot().equals(rig.ports.boot), "the boot's step is taken over: " + rig.durable.adoptedBoot());
                check(rig.ports.count("commit") == committed, "the helper commits nothing over the boot's step");
                if (result.startsWith(EdgesBoot.APPLIED)) {
                    check(rig.durable.phase() == EdgesState.Phase.ACTIVE && EdgesEngine.SLOT_A.equals(rig.durable.goodSlot())
                            && EdgesBoot.canonical(value).equals(rig.durable.goodBody()), "the record is the boot's shape in edges_a: " + rig.describe());
                } else {
                    check(rig.durable.phase() == EdgesState.Phase.OFF && rig.durable.goodSlot() == null, "the record is off: " + rig.describe());
                }
                adoptedBoots++;
            }
            if (value != null && faulty && rig.ports.bootResult.startsWith(EdgesBoot.APPLIED)
                    && !rig.ports.boot.equals(rig.durable.adoptedBoot())) {
                // A write that takes the boot's step over did not reach storage (or none was made): what the record holds is not applied to
                // the shape the overlay manager put in force, so the helper commits nothing over it until the takeover is written.
                check(rig.ports.count("commit") == committed, "nothing is committed over the boot's shape while its takeover is unwritten: " + rig.describe());
                unwrittenTakeovers++;
            }
            if (random.nextInt(3) == 0) {
                operation(() -> rig.engine.onBootCompleted());
            }
            bootAnswerIsTrue();
            rig.bootAnswerIsHonest(when());
            if (rig.ports.answer.startsWith("v=1 n=boot ") && rig.ports.answer.endsWith("s=lost") && !lost.isEmpty()
                    && rig.ports.slots.values().stream().anyMatch(slot -> slot.enabled && slot.empty)) {
                lostAtBoot++;
            }
            if (rig.ports.answer.startsWith("v=1 n=boot ") && rig.ports.answer.endsWith("s=lost") && !stale.isEmpty()) {
                staleAtBoot++;
            }
        }

        /** I11: a boot answer of "applied" names the shape that is in force and enabled alone; one of "off" has nothing enabled. */
        void bootAnswerIsTrue() {
            String answer = rig.ports.answer;
            if (!answer.startsWith("v=1 n=boot ")) {
                return;
            }
            EdgesPorts.Slots slots = rig.ports.slots();
            if (answer.endsWith("s=applied")) {
                String good = rig.durable.goodSlot();
                check(rig.durable.phase() == EdgesState.Phase.ACTIVE && good != null && rig.durable.goodBody() != null
                        && slots.enabled(good) && !slots.enabled(good.equals(EdgesEngine.SLOT_A) ? EdgesEngine.SLOT_B : EdgesEngine.SLOT_A)
                        && answer.contains("d=" + EdgesRequest.digest(rig.durable.goodBody()) + " "),
                        "I11: the boot answer applied is true of the state: " + answer + " " + rig.describe());
            } else if (answer.endsWith("s=off")) {
                check(!slots.enabled(EdgesEngine.SLOT_A) && !slots.enabled(EdgesEngine.SLOT_B),
                        "I11: the boot answer off is true of the slots: " + rig.describe());
            }
        }

        void notify(int variant) {
            switch (variant) {
                case 0:
                    say("a notification with nothing new");
                    break;
                case 1:
                    rig.ports.request = null;
                    say("a notification with the request cleared");
                    break;
                default:
                    rig.ports.answer = "";
                    say("a notification with the answer cleared");
                    break;
            }
            operation(() -> {
                rig.cold = false;
                rig.engine.run();
            });
        }

        void wake() {
            say("a wake-up");
            operation(() -> {
                rig.cold = false;
                rig.engine.wake();
            });
        }

        void coldStart() {
            say("the process dies idle");
            rig.restart();
        }

        void outside() {
            EdgesPorts.Slots slots = rig.ports.slots();
            String[] names = {EdgesEngine.SLOT_A, EdgesEngine.SLOT_B};
            String slot = names[random.nextInt(2)];
            boolean exists = slot.equals(EdgesEngine.SLOT_A) ? slots.existsA : slots.existsB;
            String other = slot.equals(EdgesEngine.SLOT_A) ? EdgesEngine.SLOT_B : EdgesEngine.SLOT_A;
            if (exists) {
                rig.ports.outsideEnable(slot, !slots.enabled(slot));
                say("a client toggles " + slot);
            } else if (rig.ports.slots.containsKey(other)) {
                rig.ports.outsideRegister(slot, rig.ports.slots.get(other).shape, random.nextBoolean());
                say("a client registers " + slot);
            } else {
                say("a client does nothing");
                return;
            }
            rig.outsideTouched = true;
            offAt = -1;
        }

        // ---- what holds after every event

        void invariants() {
            String now = when();
            rig.invariants(now, false);
            rig.ledgerCovers(now);
            rig.quarantinesAreEarned(now, BODIES);
            rig.slotsMatchTheShapeInForce(now);
            if (offAt >= 0) {
                for (String entry : rig.ports.log.subList(offAt, rig.ports.log.size())) {
                    check(!entry.startsWith("commit +edges"), "I8: a shape came back after the off: " + entry);
                }
            }
        }

        // ---- the run

        void step() {
            int pick = random.nextInt(100);
            if (pick < 30) {
                apply();
            } else if (pick < 38) {
                off();
            } else if (pick < 43) {
                check();
            } else if (pick < 51) {
                scripted();
            } else if (pick < 55) {
                refuses();
            } else if (pick < 60) {
                killAfterAnEffect();
            } else if (pick < 64) {
                writeFails();
            } else if (pick < 67) {
                healed();
            } else if (pick < 79) {
                time();
            } else if (pick < 82) {
                reboot();
            } else if (pick < 87) {
                notify(random.nextInt(3));
            } else if (pick < 91) {
                wake();
            } else if (pick < 93) {
                coldStart();
            } else if (pick < 97) {
                outside();
            } else {
                healed();
                time();
            }
            invariants();
        }

        /** The faults heal, the process restarts and is woken as often as it asks: nothing is owed after. */
        void settle() {
            heal();
            say("end: heal, restart, wake");
            rig.restart();
            rig.ports.clock += 1000;
            for (int round = 0; round < 8; round++) {
                rig.cold = false;
                rig.engine.wake();
                long delay = rig.engine.retryDelayMillis();
                if (delay < 0) {
                    break;
                }
                rig.ports.clock += Math.max(1, delay);
            }
            check(rig.engine.retryDelayMillis() == -1, "nothing is owed after the wake-ups: " + rig.describe());
            String now = when();
            rig.invariants(now, true);
            rig.ledgerCovers(now);
            rig.quarantinesAreEarned(now, BODIES);
            check(rig.ports.verificationsBegun == rig.ports.verificationsClosed, "every verification begun is closed");
        }
    }

    private static void run(int index, boolean print) {
        Trace trace = new Trace(index);
        int logged = 0;
        int written = 0;
        try {
            for (int step = 0; step < STEPS; step++) {
                trace.step();
                if (print) {
                    System.out.println("== " + trace.history.get(trace.history.size() - 1) + " | " + trace.rig.describe()
                            + " | clock " + trace.rig.ports.clock + " | answer " + trace.rig.ports.answer);
                    for (String entry : trace.rig.ports.log.subList(logged, trace.rig.ports.log.size())) {
                        System.out.println("     " + entry);
                    }
                    logged = trace.rig.ports.log.size();
                    for (String write : trace.rig.store.writes.subList(written, trace.rig.store.writes.size())) {
                        System.out.println("     [store] " + write);
                    }
                    written = trace.rig.store.writes.size();
                }
            }
            trace.settle();
        } finally {
            if (print) {
                for (String entry : trace.rig.ports.log.subList(logged, trace.rig.ports.log.size())) {
                    System.out.println("     " + entry);
                }
                for (String write : trace.rig.store.writes.subList(written, trace.rig.store.writes.size())) {
                    System.out.println("     [store] " + write);
                }
                System.out.println("== " + String.join(", ", trace.history) + " | " + trace.rig.describe());
            }
        }
    }

    public static void main(String[] args) {
        if (args.length > 0) {
            run(Integer.parseInt(args[0]), true);
            System.out.println("PASS trace " + args[0]);
            return;
        }
        for (int index = 0; index < TRACES; index++) {
            run(index, false);
        }
        System.out.println(checks + " checks, " + TRACES + " traces, " + events + " events, " + kills + " kills, " + reboots + " reboots, "
                + hardStops + " hard stops, " + lostAtBoot + " boots of a lost shape, " + staleAtBoot + " of a stale one, " + wakeRestarts
                + " deaths that only the wake answered");
        System.out.println(toldBoots + " boots with the overlay manager's step, " + adoptedBoots + " taken over, " + unwrittenTakeovers
                + " whose takeover could not be written");
        if (events < (long) TRACES * STEPS || kills < 1000 || reboots < 1000 || hardStops < 300 || lostAtBoot < 100
                || staleAtBoot < 20 || wakeRestarts < 1000 || toldBoots < 1000 || adoptedBoots < 500 || unwrittenTakeovers < 20) {
            throw new AssertionError("the traces reach what they are meant to: " + events + " events, " + kills + " kills, " + reboots
                    + " reboots, " + hardStops + " hard stops, " + lostAtBoot + " boots of a lost shape, " + staleAtBoot
                    + " of a stale one");
        }
        System.out.println("PASS");
    }
}
