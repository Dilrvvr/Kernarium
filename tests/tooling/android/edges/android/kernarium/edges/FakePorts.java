// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * A fake platform for the helper's logic: an overlay manager that keeps the slots and refuses what the real one
 * refuses (a transaction that names a slot that does not exist), a display that shows the shape of the enabled slot as
 * the framework would, a property, a setting, a clock that only moves when the logic sleeps, and hooks that stop the
 * logic where a killed process would stop.
 *
 * <p>It watches the logic from outside, for the invariants: each slot's change of what is shown is counted by what the
 * display would show, not by the calls that were made ({@link #visible}); a transaction that names a slot twice, a
 * removal of a slot that is enabled and a registration over a slot are recorded as violations.
 */
final class FakePorts implements EdgesPorts {
    /** A process that was killed: not a RuntimeException, so that nothing in the logic catches it. */
    static final class Crash extends Error {
        private static final long serialVersionUID = 1L;
    }

    /** What changes what the display shows, for a test that needs a display that disagrees. */
    interface Perturb {
        void apply(EdgesVerifier.Observed observed);
    }

    /** A slot as the overlay manager keeps it. */
    static final class FakeSlot {
        EdgesShape.Shape shape;
        boolean enabled;
        /** Whether it was ever enabled: enabling one that never was puts a new shape in force. */
        boolean everEnabled;
        /**
         * The overlay's files are empty, as after a hard stop of the machine before they were written back: the overlay
         * manager still lists the slot, enabled or not, and the display shows nothing of it.
         */
        boolean empty;
    }

    String request;
    String answer = "";
    int user;
    long clock = 100000;
    String boot = "boot-1";
    String fingerprint = "fingerprint-1";
    EdgesShape.Display display = new EdgesShape.Display(804, 1748, 320);
    int rotation;
    final Map<String, FakeSlot> slots = new HashMap<>();
    /** Everything the logic did to the platform, in order. */
    final List<String> log = new ArrayList<>();
    /** The clock at each commit that went through. */
    final List<Long> commitTimes = new ArrayList<>();
    /** The same, with whether the commit enabled a slot that had never been enabled: {time, 1 or 0}. */
    final List<long[]> commitFacts = new ArrayList<>();
    /** The boot of each commit in {@link #commitFacts}: the spacing and the window are those of one boot. */
    final List<String> commitBoots = new ArrayList<>();
    /** The writes of the answer property. */
    final List<String> answers = new ArrayList<>();
    /** The clock at each write in {@link #answers}. */
    final List<Long> answerClocks = new ArrayList<>();
    /** What the display shows changed at these times: by the helper's calls, or from outside (see {@link #outside}). */
    final List<Long> visible = new ArrayList<>();
    final List<String> visibleBoot = new ArrayList<>();
    final List<Long> visibleOutside = new ArrayList<>();
    /** While set, any registration, removal or commit is a violation: a check only reads. */
    boolean readOnly;
    /** What the overlay manager was asked that it must never be: a call that breaks the helper's own rules. */
    final List<String> violations = new ArrayList<>();
    /** Set while a test changes the slots from outside the helper. */
    private boolean outside;
    /** Stops the process after the Nth effect of the logic, counting the store's writes too; null for never. */
    Killer killer;
    /** The time a commit takes: the clock moves by it before the transaction takes effect. */
    long commitLatency;
    /** The commit, by number, that takes effect and then fails as a reply that was lost does; 0 for none. */
    int failAfterEffectNumber;
    /** From this commit on every commit is refused with no effect; 0 for none. */
    int refuseFromCommit;
    /** When set, reading the slots after this many reads throws (an overlay manager that went away); 0 for none. */
    int failSlotReadsFrom;
    private int slotReads;
    Perturb perturb;
    /** Throw {@link Crash} after the Nth event whose log entry starts with this (1 = the first); null for never. */
    String crashAfter;
    int crashOccurrence = 1;
    private int crashSeen;
    /** The commits that fail with an exception, by the number of the commit counting from 1; 0 for none. */
    int failCommitNumber;
    /** The same for a registration and a removal, each counted from 1 over every attempt; 0 for none. */
    int failRegisterNumber;
    int failUnregisterNumber;
    private int commits;
    private int registers;
    private int unregisters;
    /** Every verification that was begun must be closed. */
    int verificationsBegun;
    int verificationsClosed;
    /** Called at each sleep with the clock after it. */
    Runnable onSleep;
    /** The verification's mismatch, instead of what the display shows, for the next verifications. */
    String forcedMismatch;
    /** Called as a verification or a check starts to read the display: a mode change that lands during it. */
    Runnable onRead;
    /** Thrown by a check of the display, as a display that cannot be read throws; null for none. */
    RuntimeException checkFails;

    FakePorts() {
        this.slots.clear();
    }

    private void event(String entry) {
        log.add(entry);
        if (killer != null) {
            killer.effect(entry);
        }
        if (crashAfter != null && entry.startsWith(crashAfter) && ++crashSeen == crashOccurrence) {
            throw new Crash();
        }
    }

    /** The commits asked of the overlay manager so far, refused or not: what {@link #failCommitNumber} counts. */
    int commitAttempts() {
        return commits;
    }

    int registerAttempts() {
        return registers;
    }

    int unregisterAttempts() {
        return unregisters;
    }

    int count(String prefix) {
        int n = 0;
        for (String entry : log) {
            if (entry.startsWith(prefix)) {
                n++;
            }
        }
        return n;
    }

    /** The slot that is enabled, or null. */
    String enabledSlot() {
        for (Map.Entry<String, FakeSlot> entry : slots.entrySet()) {
            if (entry.getValue().enabled) {
                return entry.getKey();
            }
        }
        return null;
    }

    /**
     * What the framework does when the display's mode changes under an overlay: the string is anchored, so the pieces
     * keep their place relative to the centre and the bottom, and the shape follows the new size. Centred pieces only.
     */
    private static EdgesShape.Shape reshaped(EdgesShape.Shape shape, EdgesShape.Display mode) {
        if (shape.width == mode.width && shape.height == mode.height) {
            return shape;
        }
        int dx = Math.floorDiv(mode.width - shape.width, 2);
        int[] top = shape.top == null ? null : new int[] {shape.top[0] + dx, shape.top[1], shape.top[2] + dx, shape.top[3]};
        int[] bottom = shape.bottom == null ? null : new int[] {shape.bottom[0] + dx,
            mode.height - (shape.height - shape.bottom[1]), shape.bottom[2] + dx, mode.height};
        return new EdgesShape.Shape(shape.cutout, shape.radiusTop, shape.radiusBottom, shape.padding, top, bottom,
                shape.bodyRadiusTop, shape.bodyRadiusBottom, shape.bodyPadding, mode.width, mode.height);
    }

    /**
     * The shape of an overlay of the framework that is enabled at a lower priority than the helper's (the image's corner
     * emulation): what the display shows when no slot of the helper with files is enabled to override it; null for none.
     */
    EdgesShape.Shape emulation;

    EdgesVerifier.Observed observe() {
        if (onRead != null) {
            Runnable once = onRead;
            onRead = null;
            once.run();
        }
        EdgesVerifier.Observed out;
        FakeSlot enabled = null;
        for (FakeSlot slot : slots.values()) {
            if (slot.enabled && !slot.empty) {
                enabled = slot;
            }
        }
        if (enabled == null && emulation != null) {
            out = EdgesVerifier.expected(reshaped(emulation, display), rotation);
        } else if (enabled == null) {
            out = new EdgesVerifier.Observed();
            out.rotation = rotation;
            boolean flipped = (rotation & 1) != 0;
            out.width = flipped ? display.height : display.width;
            out.height = flipped ? display.width : display.height;
            for (int corner = 0; corner < 4; corner++) {
                out.center[corner] = new int[] {0, 0};
            }
        } else {
            out = EdgesVerifier.expected(reshaped(enabled.shape, display), rotation);
        }
        out.densityDpi = display.densityDpi;
        out.maxWidth = display.maxWidth;
        out.maxHeight = display.maxHeight;
        if (perturb != null) {
            perturb.apply(out);
        }
        return out;
    }

    @Override
    public String readRequest() {
        return request;
    }

    @Override
    public String readAnswer() {
        return answer;
    }

    /**
     * The clock at which the wake that recovers a run that does not end is due, or -1 when none is armed; the clock at which it was
     * asked for; and how often it was asked for and taken back.
     */
    long recoveryAt = -1;
    long recoveryArmedAt = -1;
    int recoveryArms;
    int recoveryDisarms;

    @Override
    public void armRecovery(long millis) {
        recoveryAt = clock + millis;
        recoveryArmedAt = clock;
        recoveryArms++;
        event("armRecovery " + millis);
    }

    @Override
    public void disarmRecovery() {
        recoveryAt = -1;
        recoveryDisarms++;
        event("disarmRecovery");
    }

    @Override
    public void writeAnswer(String line) {
        if (line.endsWith("s=pending") && recoveryAt < 0) {
            violations.add("a request was taken (pending) with no wake armed for the run that takes it: " + line);
        }
        // The handling of a check only reads, from its `pending` to its final answer; what a run settles before it takes the request
        // (a reconcile that finishes what a crash left) is not the check's.
        if (line.endsWith("s=pending")) {
            readOnly = request != null && request.contains(" m=c ");
        } else if (!line.startsWith("v=1 n=boot ")) {
            readOnly = false;
        }
        answer = line;
        answers.add(line);
        answerClocks.add(clock);
        event("answer " + line);
    }

    /** What the host stated at boot and what the overlay manager made of it; empty for nothing (an image whose overlay manager has no such step). */
    String bootValue = "";
    String bootResult = "";

    @Override
    public String bootValue() {
        return bootValue;
    }

    @Override
    public String bootResult() {
        return bootResult;
    }

    /**
     * The overlay manager's step at the start of a boot, as the framework makes it (the helper's calls are not involved): both slots are
     * turned off, and a value that is valid for this display puts its shape in {@code edges_a}, registered over what was there and
     * enabled. The result is what the property says: {@code applied:<digest>}, {@code none}, or {@code invalid:<why>} (a value that is
     * not valid, or that is not this display's). The value is the boot form, or empty for none.
     */
    void frameworkBoot(String value) {
        bootValue = value;
        outside = true;
        try {
            String before = shown();
            for (FakeSlot slot : slots.values()) {
                slot.enabled = false;
            }
            EdgesBoot.Decision decision = EdgesBoot.decide(value, display.width, display.height, display.densityDpi, display.maxWidth,
                    display.maxHeight, null);
            if (decision.applies()) {
                FakeSlot created = new FakeSlot();
                created.shape = EdgesShape.build(EdgesBoot.parse(value).body, display);
                created.enabled = true;
                created.everEnabled = true;
                slots.put(EdgesEngine.SLOT_A, created);
                earlierShape.put(EdgesEngine.SLOT_A, latestShape.get(EdgesEngine.SLOT_A));
                latestShape.put(EdgesEngine.SLOT_A, created.shape);
            }
            noteVisible(before);
            bootResult = decision.state;
        } finally {
            outside = false;
        }
    }

    @Override
    public int userId() {
        return user;
    }

    @Override
    public long elapsedRealtime() {
        return clock;
    }

    @Override
    public void sleep(long millis) {
        clock += millis;
        log.add("sleep " + millis);
        if (onSleep != null) {
            onSleep.run();
        }
    }

    @Override
    public String bootToken() {
        return boot;
    }

    @Override
    public String fingerprint() {
        return fingerprint;
    }

    /** What the first read of the display's mode costs (a call to the display service): the clock moves by it. */
    long displayMillis;
    /** What registering a check's listener costs: it is part of the check's time, as the platform's check counts it. */
    long setupMillis;

    @Override
    public EdgesShape.Display display() {
        clock += displayMillis;
        return display;
    }

    @Override
    public Slots slots() {
        if (failSlotReadsFrom != 0 && ++slotReads >= failSlotReadsFrom) {
            throw new IllegalStateException("the overlay manager is gone");
        }
        FakeSlot a = slots.get(EdgesEngine.SLOT_A);
        FakeSlot b = slots.get(EdgesEngine.SLOT_B);
        return new Slots(a != null, a != null && a.enabled, b != null, b != null && b.enabled);
    }

    @Override
    public void unregister(String slot) throws EdgesException {
        unregisters++;
        if (readOnly) {
            violations.add("unregister while only reading");
        }
        if (unregisters == failUnregisterNumber) {
            throw new EdgesException("unregister refused");
        }
        FakeSlot existing = slots.get(slot);
        if (existing == null) {
            throw new EdgesException("no such slot " + slot);
        }
        if (existing.enabled && !outside) {
            violations.add("unregister of the enabled slot " + slot);
        }
        String before = shown();
        slots.remove(slot);
        noteVisible(before);
        event("unregister " + slot);
    }

    @Override
    public void register(String slot, EdgesShape.Shape shape) throws EdgesException {
        registers++;
        if (registers == failRegisterNumber) {
            throw new EdgesException("register refused");
        }
        if (slots.containsKey(slot)) {
            throw new EdgesException("slot " + slot + " exists");
        }
        if (readOnly) {
            violations.add("register while only reading");
        }
        if (!slot.equals(EdgesEngine.SLOT_A) && !slot.equals(EdgesEngine.SLOT_B)) {
            violations.add("register of " + slot);
        }
        FakeSlot created = new FakeSlot();
        created.shape = shape;
        slots.put(slot, created);
        earlierShape.put(slot, latestShape.get(slot));
        latestShape.put(slot, shape);
        event("register " + slot);
    }

    @Override
    public Verification beginVerification() {
        log.add("begin-verification");
        verificationsBegun++;
        return new Verification() {
            @Override
            public EdgesVerifier.Result await(EdgesVerifier.Target target, long timeoutMillis) {
                log.add("await " + timeoutMillis);
                return judge(target, timeoutMillis, false);
            }

            @Override
            public void close() {
                verificationsClosed++;
            }
        };
    }

    @Override
    public void commit(String enable, String disableFirst, String disableSecond) throws EdgesException {
        commits++;
        if (readOnly) {
            violations.add("commit while only reading");
        }
        clock += commitLatency;
        if (commits == failCommitNumber || (refuseFromCommit != 0 && commits >= refuseFromCommit)) {
            throw new EdgesException("commit refused");
        }
        // The real overlay manager refuses the whole transaction for a name it does not know.
        for (String name : new String[] {enable, disableFirst, disableSecond}) {
            if (name != null && !slots.containsKey(name)) {
                violations.add("a commit names the absent slot " + name);
                throw new EdgesException("unknown overlay in " + enable + "/" + disableFirst + "/" + disableSecond);
            }
        }
        if (enable != null && (enable.equals(disableFirst) || enable.equals(disableSecond))
                || disableFirst != null && disableFirst.equals(disableSecond)) {
            violations.add("a commit names a slot twice: " + enable + "/" + disableFirst + "/" + disableSecond);
            throw new EdgesException("a slot twice");
        }
        String before = shown();
        boolean fresh = enable != null && !slots.get(enable).everEnabled;
        if (enable != null) {
            slots.get(enable).enabled = true;
            slots.get(enable).everEnabled = true;
        }
        for (String name : new String[] {disableFirst, disableSecond}) {
            if (name != null) {
                slots.get(name).enabled = false;
            }
        }
        noteVisible(before);
        commitTimes.add(clock);
        commitFacts.add(new long[] {clock, fresh ? 1 : 0});
        commitBoots.add(boot);
        event("commit +" + enable + " -" + disableFirst + (disableSecond == null ? "" : " -" + disableSecond));
        if (commits == failAfterEffectNumber) {
            throw new EdgesException("the reply was lost");
        }
    }

    /** What the display shows, by what is enabled: a change of it is a change a person can see. */
    private String shown() {
        StringBuilder out = new StringBuilder();
        for (String name : new String[] {EdgesEngine.SLOT_A, EdgesEngine.SLOT_B}) {
            FakeSlot slot = slots.get(name);
            out.append(slot != null && slot.enabled ? name + "#" + System.identityHashCode(slot.shape) : "-").append(' ');
        }
        return out.toString();
    }

    private void noteVisible(String before) {
        if (!before.equals(shown())) {
            if (outside) {
                visibleOutside.add(clock);
            } else {
                visible.add(clock);
                visibleBoot.add(boot);
            }
        }
    }

    /** A change of the slots from outside the helper, as another privileged client or a shell makes. */
    void outsideEnable(String slot, boolean enabled) {
        outside = true;
        try {
            String before = shown();
            slots.get(slot).enabled = enabled;
            slots.get(slot).everEnabled |= enabled;
            noteVisible(before);
        } finally {
            outside = false;
        }
    }

    /**
     * The machine was stopped hard before the overlay's files were written back: the slot stays registered, and
     * enabled if it was, with empty files. A slot that does not exist loses nothing.
     */
    void loseFiles(String slot) {
        FakeSlot existing = slots.get(slot);
        if (existing != null) {
            existing.empty = true;
        }
    }

    /**
     * The machine was stopped hard and the overlay manager's list is as it was, but the files of the slot are those of the
     * overlay it held before its latest registration (a stale overlay): the display shows the earlier shape, which may be
     * another body's. A slot with no earlier registration keeps what it has.
     */
    void revertFiles(String slot) {
        FakeSlot existing = slots.get(slot);
        EdgesShape.Shape earlier = earlierShape.get(slot);
        if (existing != null && earlier != null) {
            existing.shape = earlier;
        }
    }

    /** The shape of each slot's registration before its latest one. */
    private final Map<String, EdgesShape.Shape> earlierShape = new HashMap<>();
    private final Map<String, EdgesShape.Shape> latestShape = new HashMap<>();

    /** What the display shows now, without the hooks and the clock a read of the helper moves: for a test's own oracle. */
    EdgesVerifier.Observed displayNow() {
        Runnable saved = onRead;
        onRead = null;
        try {
            return observe();
        } finally {
            onRead = saved;
        }
    }

    /** A slot registered from outside, enabled or not. */
    void outsideRegister(String slot, EdgesShape.Shape shape, boolean enabled) {
        outside = true;
        try {
            String before = shown();
            FakeSlot created = new FakeSlot();
            created.shape = shape;
            created.enabled = enabled;
            created.everEnabled = enabled;
            slots.put(slot, created);
            noteVisible(before);
        } finally {
            outside = false;
        }
    }

    /** The clock advances by this between the polls of a verification that does not end at the first. */
    static final long POLL_MILLIS = EdgesVerifier.POLL_MILLIS;
    /** Called between two polls of a verification: where a test lets the display change while it is waited for. */
    Runnable onPoll;
    /** What one read of the display costs: the clock moves by it as the display is read. */
    long observeMillis;

    private EdgesVerifier.Observed read() {
        clock += observeMillis;
        return observe();
    }

    /** The production loop, on this clock: a read and a wait move it, and a check's time is kept across its reads. */
    private EdgesVerifier.Result judge(EdgesVerifier.Target target, long timeoutMillis, boolean strict) {
        if (forcedMismatch != null) {
            return EdgesVerifier.Result.failed(forcedMismatch);
        }
        return EdgesVerifier.poll(target, this::read, () -> clock, millis -> {
            clock += millis;
            if (onPoll != null) {
                onPoll.run();
            }
            return true;
        }, timeoutMillis, strict);
    }

    @Override
    public EdgesVerifier.Result check(EdgesVerifier.Target target, long timeoutMillis) {
        log.add("check");
        if (checkFails != null) {
            throw checkFails;
        }
        // The time of a check runs from the call, so the listener's registration is spent from it; none is left to read with when
        // it took all of it.
        long left = timeoutMillis - setupMillis;
        clock += setupMillis;
        if (left <= 0) {
            return EdgesVerifier.Result.inconclusive("the display was not read: the time was spent in setting up");
        }
        return judge(target, left, true);
    }
}
