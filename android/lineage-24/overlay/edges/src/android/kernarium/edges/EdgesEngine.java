// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

/**
 * The helper's logic: one request in, one answer out, with the overlay slots, the trial and the ledger between them.
 * It runs only in the system user's process, and it reaches the platform only through {@link EdgesPorts}.
 *
 * <p>A request goes through, in this order: the answered-id test (a request already answered writes nothing), the
 * grammar, then a check (which only reads), an off, or a new shape. A new shape waits for the ledger and the spacing
 * of commits, goes into the slot that is not in force, is recorded as a trial before it is enabled, is verified
 * against the display and either becomes the slot in force or is rolled back.
 *
 * <p>Every commit that changes what is enabled is one counted operation. Its phase and its ledger entry are written
 * before the commit is sent; the commit is sent only when that write reached storage (a rollback of an unverified
 * shape is the one commit that is sent anyway, counted in memory). What happened is read back from the slots after any
 * exception, and the entry goes only when the slots show that nothing changed. The state that ends the operation and the
 * answer to its request are one write, and an answer is published only after the write that holds it reached storage:
 * a request whose records cannot be written is not answered, and the host, which times out, keeps its safe area. A
 * process that dies at any step leaves a phase; the next start settles it from the slots, and work that is owed (a
 * rollback or an off that the ledger does not allow yet) is done as soon as it is allowed: {@link #retryDelayMillis}
 * says when to ask.
 *
 * <p>At the first settling of a boot the record takes over what the overlay manager did at that boot, which no run of
 * this class counts: the shape the host stated is in {@link #SLOT_A}, or both slots are off ({@link #adoptBoot}).
 */
final class EdgesEngine {
    /** The two slots, the only overlay names the helper uses. */
    static final String SLOT_A = "edges_a";
    static final String SLOT_B = "edges_b";
    /** At most one commit in this time; a request that needs one waits, and a newer request replaces it. */
    static final long COMMIT_SPACING_MILLIS = 5000;
    /** The longest a commit's verification waits for the display. */
    static final long VERIFY_MILLIS = 5000;
    /** The longest a check waits for the display to show what it checks. */
    static final long CHECK_MILLIS = 2000;
    /**
     * The time of the whole boot display read: the read of the display's mode, the registration of the check's listener and the
     * observations all spend it, and no further call starts once it is out. The helper's one worker is the host's first request's
     * too, and the host allows 3 s from its write to {@code pending}: the read costs at most this and the one call that was in
     * flight when it ran out (a mode read, a registration or an observation, each normally tens of milliseconds), so {@code pending}
     * is in time whenever that call takes under two seconds. A call to the display service that never returns is not covered.
     */
    static final long BOOT_READ_MILLIS = 1000;
    /** At most this many shape changes in the window of {@link EdgesState#CHURN_WINDOW_MILLIS}. */
    static final int CHURN_LIMIT = 12;
    /** How many requests one run takes one after another. */
    static final int MAXIMUM_ROUNDS = 8;
    /** How long owed work that the ledger allows waits before it is tried again. */
    static final long RETRY_MILLIS = 60000;
    /**
     * How long after a run begins the helper is woken if the run has not ended. The run asks for that wake before it takes
     * anything and takes it back when it ends, so a process that dies in the run (a kill, a crash) leaves the wake, which the
     * job scheduler holds, and not the scheduler's restart of the job, to start the next one. That one settles what the dead
     * run left and takes the request the key still holds. A request that the dead process took is therefore answered, as the
     * next process's own verification says, at most {@code RECOVERY_MILLIS} plus the wake's slack of one second (see
     * {@link EdgesJobService}) after the run began, and the next process's own time to start and settle.
     */
    static final long RECOVERY_MILLIS = 8000;

    private static final EdgesState.Phase OFF = EdgesState.Phase.OFF;
    private static final EdgesState.Phase ACTIVE = EdgesState.Phase.ACTIVE;
    private static final EdgesState.Phase ENABLING = EdgesState.Phase.ENABLING;
    private static final EdgesState.Phase VERIFYING = EdgesState.Phase.VERIFYING;
    private static final EdgesState.Phase ROLLING_BACK = EdgesState.Phase.ROLLING_BACK;
    private static final EdgesState.Phase NEEDS_ROLLBACK = EdgesState.Phase.NEEDS_ROLLBACK;
    private static final EdgesState.Phase DISABLING_OFF = EdgesState.Phase.DISABLING_OFF;
    private static final EdgesState.Phase NEEDS_OFF = EdgesState.Phase.NEEDS_OFF;
    private static final EdgesState.Phase CLEANING_STRAY = EdgesState.Phase.CLEANING_STRAY;
    private static final EdgesState.Outcome NO_OUTCOME = EdgesState.Outcome.NONE;

    /** How settling work ended. */
    private enum Status {
        SETTLED, BUSY, FAILED
    }

    /** Whether a commit that went to the overlay manager changed the slots. */
    private enum Effect {
        DONE, NONE, CHANGED
    }

    /** How settling ended, and whether the answer that went with it reached storage. */
    private static final class Settle {
        final Status status;
        final boolean answered;

        Settle(Status status, boolean answered) {
            this.status = status;
            this.answered = answered;
        }
    }

    /** What a request came to: a state to answer, which may already be recorded, or nothing to answer yet. */
    private static final class Done {
        static final Done SUPERSEDED = new Done(null, false);
        static final Done UNPERSISTED = new Done(null, false);

        final String state;
        final boolean recorded;

        private Done(String state, boolean recorded) {
            this.state = state;
            this.recorded = recorded;
        }

        /** A state whose answer is still to be recorded. */
        static Done say(String state) {
            return new Done(state, false);
        }

        /** A state whose answer was recorded with the transition that ended the operation. */
        static Done recorded(String state) {
            return new Done(state, true);
        }
    }

    /** A request being handled. */
    private static final class Req {
        final EdgesRequest.Parsed parsed;
        final String digest;
        final String boot;

        Req(EdgesRequest.Parsed parsed, String digest, String boot) {
            this.parsed = parsed;
            this.digest = digest;
            this.boot = boot;
        }

        String line(String state) {
            return EdgesRequest.answer(parsed.id, parsed.generation, digest, state);
        }

        EdgesState.Answer answer(String state) {
            return new EdgesState.Answer(parsed.id, line(state), boot);
        }
    }

    private final EdgesPorts ports;
    private final EdgesState state;
    private boolean reconciled;
    /**
     * A write that the boot owes did not reach storage: the one that takes the boot's step over, or the one that repairs a record
     * that could not be read. Nothing is settled or served until it does.
     */
    private boolean adoptionPending;
    /** The write that puts the request the key holds on record did not reach storage: nothing was done or answered for it, and the wake tries again. */
    private boolean unrecorded;
    /** Whether an entry point of this process has been called: the first one of a boot is the boot receiver's. */
    private boolean contacted;
    /**
     * The request the key held when the first entry point of this process was the boot broadcast, or null. The host writes its
     * requests once the system has booted, which is after that broadcast: what the key holds then is what the machine stopped
     * with, so that a record that an older helper left cut short (and that names no request) can give up that request, and no other.
     */
    private EdgesRequest.Parsed boundaryRequest;

    EdgesEngine(EdgesPorts ports, EdgesState state) {
        this.ports = ports;
        this.state = state;
    }

    /** An entry point begins: the wake that recovers a run that does not end is asked for first, before anything else is done. */
    private void begin() {
        ports.armRecovery(RECOVERY_MILLIS);
    }

    /** The first call of this process: when it is the boot broadcast, the request the key holds is the one the last boot left. */
    private void contact(boolean boot) {
        if (!contacted && boot) {
            try {
                String line = ports.readRequest();
                boundaryRequest = line == null || line.isEmpty() ? null : EdgesRequest.parse(line);
            } catch (RuntimeException e) {
                boundaryRequest = null;
            }
        }
        contacted = true;
    }

    /**
     * An entry point ended. The wake is taken back only when the run ended: a process that died never gets here, and an
     * exception that left the run unfinished leaves the wake, which then settles what is left.
     */
    private void end(boolean ended) {
        if (ended) {
            ports.disarmRecovery();
        }
    }

    /** Whether this process may arm the job and act: only the system user's does. */
    boolean shouldAct() {
        return ports.userId() == 0;
    }

    private static String other(String slot) {
        return SLOT_A.equals(slot) ? SLOT_B : SLOT_A;
    }

    private static boolean any(EdgesPorts.Slots slots) {
        return slots.enabled(SLOT_A) || slots.enabled(SLOT_B);
    }

    /** The first boot broadcast: settles what a crash left, answers. */
    synchronized void onBoot() {
        onBoot(true);
    }

    /** As {@link #onBoot()}; with {@code armed} false the helper is not watching the key yet, so it advertises nothing. */
    synchronized void onBoot(boolean armed) {
        if (!shouldAct()) {
            return;
        }
        begin();
        contact(true);
        boolean ended = false;
        try {
            reconcile();
            if (armed && reconciled) {
                answerBoot();
            }
            ended = true;
        } finally {
            end(ended);
        }
    }

    /** The later boot broadcast: answers when no request has been answered since. */
    synchronized void onBootCompleted() {
        onBootCompleted(true);
    }

    synchronized void onBootCompleted(boolean armed) {
        if (!shouldAct()) {
            return;
        }
        begin();
        contact(false);
        boolean ended = false;
        try {
            if (!reconciled) {
                reconcile();
            }
            if (armed && reconciled) {
                answerBoot();
            }
            ended = true;
        } finally {
            end(ended);
        }
    }

    /** What a read of the display for the boot answer came to. */
    private enum Read {
        /** The display shows the recorded body. */
        SHOWN,
        /** It does not: a read that could tell. */
        NOT_SHOWN,
        /** No read could be made or it could not tell (a mode the body cannot be built for, a display that changed its mode, a read that failed). */
        UNKNOWN
    }

    /** The boot answer that this process wrote from a read of the display that could tell, or null. */
    private String bootLineFromARead;

    /**
     * The boot answer says {@code applied} only for a shape that the display shows now, read as a check reads it. The
     * overlay manager keeps its list and the helper its record across a stop of the machine, but the files of an
     * overlay that was written just before it may be empty at the next start, and the overlay manager still lists the
     * overlay enabled: the record and the slots then say a shape is in force that nothing shows. Anything but a display
     * that shows it (another shape, a part of it, a mode it cannot be built for, a read that fails or cannot tell) is
     * {@code lost}, and nothing is repaired here: the next request does that.
     *
     * <p>The display is read once per boot: the helper's one worker takes the second boot broadcast and the host's first
     * request in turn, and a read of up to {@link #BOOT_READ_MILLIS} in the second would be waited for by that request. A process
     * that has written an answer from a read that could tell does not read again while the property still holds it. One
     * that has not (its first broadcast was missed or advertised nothing, the read could not tell, or the answer is gone)
     * reads.
     */
    private void answerBoot() {
        String current = ports.readAnswer();
        if (current != null && !current.isEmpty() && !current.startsWith("v=1 n=boot ")) {
            return;
        }
        if (bootLineFromARead != null && bootLineFromARead.equals(current)) {
            return;
        }
        EdgesPorts.Slots slots = ports.slots();
        String good = state.goodSlot();
        String body = state.goodBody();
        String line;
        Read read = null;
        if (!any(slots)) {
            line = EdgesRequest.answer("boot", -1, "off", "off");
        } else if (state.phase() == ACTIVE && good != null && body != null && slots.enabled(good)
                && !slots.enabled(other(good)) && (read = readDisplay(body)) == Read.SHOWN) {
            line = EdgesRequest.answer("boot", -1, EdgesRequest.digest(body), "applied");
        } else {
            line = EdgesRequest.answer("boot", -1, null, "lost");
        }
        if (!line.equals(current)) {
            ports.writeAnswer(line);
        }
        if (read == Read.SHOWN || read == Read.NOT_SHOWN) {
            bootLineFromARead = line;
        }
    }

    /**
     * Whether the display shows the recorded body now, for the display's present mode: a check's read, with the boot's bound.
     * It costs one read when the shape is shown, and at most {@link #BOOT_READ_MILLIS} and the call in flight when that is out when
     * it is not, counted from the first read of the display's mode; a read that shows the shape after that time is not taken for it,
     * and a mode read that took all of it leaves nothing to read with.
     */
    private Read readDisplay(String body) {
        try {
            final long start = ports.elapsedRealtime();
            EdgesRequest.Body parsed = EdgesRequest.parseBody(body.split(" ", -1), 0);
            EdgesVerifier.Target target = parsed == null ? null : target(parsed, ports.display());
            if (target == null) {
                return Read.UNKNOWN;
            }
            final long left = BOOT_READ_MILLIS - (ports.elapsedRealtime() - start);
            if (left <= 0) {
                return Read.UNKNOWN;
            }
            EdgesVerifier.Result result = ports.check(target, left);
            return result.shown() ? Read.SHOWN : result.failed() ? Read.NOT_SHOWN : Read.UNKNOWN;
        } catch (RuntimeException e) {
            return Read.UNKNOWN;
        }
    }

    /**
     * Brings the state and the overlay manager back in step. An operation that did not end is settled from the slots
     * (a rollback or an off that was owed is done now when the ledger allows it), a record that cannot be read is
     * treated as owed an off, and then the recorded slot in force follows what is enabled. Only an operation the state
     * records is ever repaired in the overlay manager: what a shell changed is left for a check to report and for the next
     * apply to put right.
     */
    synchronized void reconcile() {
        if (!shouldAct()) {
            return;
        }
        if (!reconciled) {
            if (!adoptBoot()) {
                // The record is the one the boot found, which a settling would apply to the shape the boot put in force: it is
                // left as it is until the takeover can be written, and the wake asks again.
                adoptionPending = true;
                return;
            }
            reconciled = true;
        }
        if (!checkDoubt()) {
            // A record that cannot be read is repaired before anything is settled or served: what a request put in force over it
            // would be taken over by the boot's step at the next start of this process, because the boot was not recorded.
            reconciled = false;
            adoptionPending = true;
            return;
        }
        adoptionPending = false;
        if (settle().status == Status.SETTLED) {
            sync();
        }
    }

    /**
     * Takes over what the overlay manager did at this boot, once: it put the shape the host stated in force (the overlay
     * {@code edges_a}, with {@code edges_b} off) or turned both slots off, and said which in {@link EdgesBoot#RESULT_PROPERTY}.
     * The record follows it with no commit, so that the host's first request, which asks for that same shape, only verifies it
     * and no overlay changes after the boot's own step: {@code applied} records {@code edges_a} in force with the value's body, any
     * other result records off. What the record held before (a shape a run left, a trial that a stop cut short) is replaced; the
     * body of a cut-short trial is quarantined as it would be, unless it is the boot's own shape, which the overlay manager
     * judged anew and which a request for it must not be refused for. The boot's budget of changes is untouched.
     *
     * <p>It is taken over at the first settling of a boot only, and the boot is recorded with it: whatever a later request changes
     * is the helper's own. Nothing is taken over when the overlay manager said nothing (an image without the step, so that the
     * record follows the slots as before), when the record cannot be read, or when the slots are not as the result says
     * (the overlay manager failed after it said it): those are left to the settling that follows.
     *
     * <p>The write that takes it over is required: false is returned when it was due and did not reach storage, and nothing
     * is settled or served until a later try writes it (a settling of what the record holds, a trial that a stop cut short, would
     * be applied to the shape the boot put in force). The same write retires the request an earlier boot took and did not
     * answer, so that the key, which still holds it, is not taken for a new request over the boot's shape; a record that an
     * older helper left cut short names no request but in a trial, and {@link #legacyRequest} says which the key holds then.
     */
    private boolean adoptBoot() {
        final String boot = ports.bootToken();
        final String result = ports.bootResult();
        if (result == null || result.isEmpty() || boot.equals(state.adoptedBoot()) || state.unreadable()
                || state.phase() == EdgesState.Phase.DOUBT) {
            return true;
        }
        EdgesPorts.Slots slots = ports.slots();
        String body = null;
        boolean applied = result.startsWith(EdgesBoot.APPLIED);
        if (applied) {
            String canonical = EdgesBoot.canonical(ports.bootValue());
            if (canonical != null && result.equals(EdgesBoot.APPLIED + EdgesRequest.digest(canonical))) {
                body = canonical;
            }
        }
        boolean consistent = applied ? body != null && slots.enabled(SLOT_A) && !slots.enabled(SLOT_B) : !any(slots);
        EdgesState.Tx tx = state.tx().adopted(boot);
        final String taken = state.inProgressId();
        final String given = taken != null ? (boot.equals(state.inProgressBoot()) ? null : taken) : legacyRequest();
        if (given != null) {
            tx.retire(given, boot);
        }
        if (consistent) {
            EdgesState.Phase phase = state.phase();
            EdgesState.Trial trial = state.trial();
            if (trial != null && (phase == ENABLING || phase == VERIFYING) && (body == null || !body.equals(trial.body))) {
                record(tx, EdgesState.Outcome.INTERRUPTED);
            }
            tx.phase(applied ? ACTIVE : OFF).good(applied ? SLOT_A : null, body).clearTrial().clearFallback();
        }
        return tx.commit();
    }

    /**
     * The request that an operation an older helper left cut short was for, when the record does not say it was taken (such a
     * helper put no request on record before its first effect), or null. A trial names its request. An off or a clean-up of a stray
     * slot does not: it is the request that the key held when the machine stopped, which is what the key holds at the boot
     * broadcast of this boot (the host writes after it) and is of that kind. A request that the key holds later, or of another
     * kind, may be one the host wrote for this boot, and is served.
     */
    private String legacyRequest() {
        final EdgesState.Phase phase = state.phase();
        if (phase.settled()) {
            return null;
        }
        final EdgesState.Trial trial = state.trial();
        if (trial != null && trial.id != null && !trial.id.isEmpty()) {
            return trial.id.equals(state.answeredId()) ? null : trial.id;
        }
        final EdgesRequest.Parsed parsed = boundaryRequest;
        if (parsed == null || parsed.error != null || parsed.mode == 'c' || parsed.id.equals(state.answeredId())) {
            return null;
        }
        return phase == DISABLING_OFF && parsed.isOff() || phase == CLEANING_STRAY && !parsed.isOff() ? parsed.id : null;
    }

    /**
     * A record that cannot be read, or that names no phase, says nothing about what is enabled: on any doubt the
     * shape is turned off. Writing the owed off replaces the record.
     */
    private boolean checkDoubt() {
        if (state.unreadable() || state.phase() == EdgesState.Phase.DOUBT) {
            // The boot is recorded with the repair: a later settling of this boot (the process restarted) must not take the boot's
            // shape over whatever a request put in force after it. False when the repair did not reach storage.
            return state.tx().phase(NEEDS_OFF).good(null, null).clearTrial().clearFallback().adopted(ports.bootToken()).commit();
        }
        return true;
    }

    /**
     * The job's body: takes the key's request, then any newer one, until the key holds a request that was already
     * answered. Each round that finds a request answered finally writes nothing, or restores a lost final answer.
     */
    synchronized void run() {
        if (!shouldAct()) {
            return;
        }
        begin();
        contact(false);
        boolean ended = false;
        try {
            final boolean late = adoptionPending;
            if (!reconciled) {
                reconcile();
            }
            if (reconciled) {
                if (late) {
                    // the boot's answer, owed since the takeover could not be written: no later broadcast may come to give it
                    answerBoot();
                }
                requests();
            }
            ended = true;
        } finally {
            end(ended);
        }
    }

    /**
     * What a timed wake-up does: settles what is owed, now that the ledger or the time allows it, and takes the request
     * the key holds, which may have been left open by a write that failed.
     */
    synchronized void wake() {
        if (!shouldAct()) {
            return;
        }
        begin();
        contact(false);
        boolean ended = false;
        try {
            final boolean late = adoptionPending;
            reconcile();
            if (reconciled) {
                if (late) {
                    // the boot's answer, owed since the takeover could not be written
                    answerBoot();
                }
                requests();
            }
            ended = true;
        } finally {
            end(ended);
        }
    }

    /**
     * How long from now until work that is owed should be tried, or -1 when none is owed. Work that waits for the ledger
     * is due when the oldest commit in the window leaves it; work that failed is tried again after {@link #RETRY_MILLIS}.
     */
    synchronized long retryDelayMillis() {
        if (!shouldAct()) {
            return -1;
        }
        if (adoptionPending || unrecorded) {
            return RETRY_MILLIS;
        }
        if (state.phase().settled()) {
            return -1;
        }
        final String boot = ports.bootToken();
        final long now = ports.elapsedRealtime();
        if (state.activeCount(now, boot) + 1 > CHURN_LIMIT) {
            long oldest = state.oldestActive(now, boot);
            // An entry past the window is a commit still in flight, which only a write ends: it is asked for again later.
            long delay = oldest + EdgesState.CHURN_WINDOW_MILLIS - now;
            return delay > 0 ? delay : RETRY_MILLIS;
        }
        return RETRY_MILLIS;
    }

    private void requests() {
        unrecorded = false;
        try {
            for (int round = 0; round < MAXIMUM_ROUNDS; round++) {
                String line = ports.readRequest();
                if (line == null || line.isEmpty()) {
                    return;
                }
                if (!handle(EdgesRequest.parse(line))) {
                    return;
                }
            }
        } catch (RuntimeException e) {
            // Whatever stopped an operation, settle what it left before the process goes on.
            reconcile();
            throw e;
        }
    }

    /** Handles a parsed line; returns true when the key should be read again for a newer one. */
    private boolean handle(EdgesRequest.Parsed parsed) {
        if (parsed.error != null) {
            writeIfChanged(EdgesRequest.answer(parsed.id, parsed.generation, null, parsed.error));
            return false;
        }
        final String boot = ports.bootToken();
        // The answered-id test comes before anything is written: a notification that changed nothing costs nothing.
        // The id outlives a reboot, so that nothing takes the previous boot's request as a new one; its answer line
        // is only put back in the boot it was given in. Only the last answered id is kept: the host sends a fresh id with
        // every request and never an older one again.
        if (parsed.id.equals(state.answeredId())) {
            String line = state.answeredLine();
            if (line != null && boot.equals(state.answeredBoot())) {
                writeIfChanged(line);
            }
            return false;
        }
        // The answer of an off request names `off`, not the digest of its body.
        final Req req = new Req(parsed, parsed.isOff() ? "off" : parsed.digest(), boot);
        // The request is on record before anything is done or said for it (`pending` included: a stop after it with no record would
        // leave the next boot to take the request as new): a stop leaves the record, and the next boot, which finds the request in
        // the key, gives it up at its own takeover and does not do it again over what it put in force. A check changes nothing
        // and is not recorded. Without the record nothing is done and nothing is answered: the host times out and keeps its
        // safe area, and the wake takes the request again.
        if (parsed.mode != 'c' && !(parsed.id.equals(state.inProgressId()) && boot.equals(state.inProgressBoot()))
                && !state.tx().inProgress(parsed.id, boot).commit()) {
            unrecorded = true;
            return false;
        }
        writeIfChanged(req.line("pending"));
        Done done = decide(req);
        if (done == Done.SUPERSEDED) {
            return true;
        }
        if (done == Done.UNPERSISTED) {
            // A record that did not reach storage is no answer: the property stays pending, and the host times out.
            return false;
        }
        if (!done.recorded && !state.tx().answer(req.answer(done.state)).commit()) {
            return false;
        }
        ports.writeAnswer(req.line(done.state));
        return !stillTheRequest(parsed.id);
    }

    private void writeIfChanged(String line) {
        if (!line.equals(ports.readAnswer())) {
            ports.writeAnswer(line);
        }
    }

    private boolean stillTheRequest(String id) {
        String line = ports.readRequest();
        if (line == null) {
            return false;
        }
        EdgesRequest.Parsed now = EdgesRequest.parse(line);
        return now.error == null && id.equals(now.id);
    }

    private Done decide(Req req) {
        if (req.parsed.mode == 'c') {
            return check(req);
        }
        return req.parsed.isOff() ? off(req) : apply(req);
    }

    /** A target for the body in the display, or null when the body does not fit it. */
    private static EdgesVerifier.Target target(EdgesRequest.Body body, EdgesShape.Display display) {
        if (!EdgesShape.legal(body, display)) {
            return null;
        }
        EdgesShape.Shape shape = EdgesShape.build(body, display);
        return shape == null ? null : new EdgesVerifier.Target(body, shape, display);
    }

    /**
     * A check only reads: it never reaches a commit, a registration or a removal, and a repair is a separate, later
     * apply. What an operation left owed is not repaired by it either; the check says the shape is lost.
     */
    private Done check(Req req) {
        final String body = req.parsed.body == null ? null : req.parsed.canonical();
        EdgesVerifier.Target target = null;
        EdgesVerifier.Result held = null;
        EdgesPorts.Slots slots = ports.slots();
        if (body != null) {
            target = target(req.parsed.body, ports.display());
            if (target != null) {
                // A shape that is in force and shown is in force, whatever the quarantine says of earlier trials of its body.
                held = holds(slots, body, target);
                if (held.shown()) {
                    return Done.say("applied");
                }
            }
            if (state.quarantined(body, ports.fingerprint(), req.boot)) {
                return Done.say("refused:quarantined");
            }
            if (target == null) {
                return Done.say("refused:range");
            }
        }
        if (target == null) {
            return Done.say(any(slots) ? "lost" : "off");
        }
        return Done.say(held.shown() ? "applied" : held.inconclusive() ? "refused:range" : "lost");
    }

    /**
     * Whether the shape is in force: settled, the recorded body the requested one, the good slot enabled and the other
     * not, the display showing it. A recorded body that is not the requested one, or slots that are not as recorded, are
     * not in force whatever the display shows.
     */
    private EdgesVerifier.Result holds(EdgesPorts.Slots slots, String body, EdgesVerifier.Target target) {
        String good = state.goodSlot();
        String goodBody = state.goodBody();
        if (state.phase() != ACTIVE || good == null || goodBody == null || !goodBody.equals(body)) {
            return EdgesVerifier.Result.failed("another shape is in force");
        }
        if (!slots.enabled(good) || slots.enabled(other(good))) {
            return EdgesVerifier.Result.failed("the slots are not as recorded");
        }
        return ports.check(target, CHECK_MILLIS);
    }

    // ---- the ledger's gate

    /**
     * The gate for {@code needed} more commits: the ledger must hold them in the window, then the spacing of commits
     * is waited out. Null when the commits may go now.
     */
    private Done gate(Req req, int needed) {
        if (state.activeCount(ports.elapsedRealtime(), req.boot) + needed > CHURN_LIMIT) {
            return Done.say("refused:busy");
        }
        while (true) {
            long now = ports.elapsedRealtime();
            long last = state.lastCommit(now, req.boot);
            long wait = last < 0 ? 0 : last + COMMIT_SPACING_MILLIS - now;
            if (wait <= 0) {
                return null;
            }
            ports.sleep(Math.min(wait, 500));
            if (!stillTheRequest(req.parsed.id)) {
                return Done.SUPERSEDED;
            }
        }
    }

    /**
     * Sends one transaction and says what it did. After any exception the slots are read: only when they are as they
     * were did it change nothing; a transaction whose reply was lost, or that changed some of the slots, is a commit
     * that was made.
     */
    private Effect transact(String enable, String first, String second) {
        EdgesPorts.Slots before = ports.slots();
        try {
            ports.commit(enable, first, second);
            return Effect.DONE;
        } catch (EdgesPorts.EdgesException e) {
            try {
                return before.sameAs(ports.slots()) ? Effect.NONE : Effect.CHANGED;
            } catch (RuntimeException unknown) {
                return Effect.CHANGED;
            }
        }
    }

    /** Settled by what is enabled: the preferred slot when it is, else the one that is; its body only for the preferred one. */
    private static EdgesState.Tx settled(EdgesState.Tx tx, EdgesPorts.Slots live, String prefer, String preferBody) {
        String slot = prefer != null && live.enabled(prefer) ? prefer
                : live.enabled(SLOT_A) ? SLOT_A : live.enabled(SLOT_B) ? SLOT_B : null;
        return tx.phase(slot == null ? OFF : ACTIVE).good(slot, slot != null && slot.equals(prefer) ? preferBody : null);
    }

    /** Records what the trial came to, once: the outcome, and with it the quarantine of a body that failed. */
    private void record(EdgesState.Tx tx, EdgesState.Outcome outcome) {
        EdgesState.Trial trial = state.trial();
        if (trial != null && outcome != NO_OUTCOME) {
            tx.outcome(trial, outcome, ports.fingerprint(), ports.bootToken());
        }
    }

    /** Settled and nothing in force, every trace of an operation cleared. */
    private EdgesState.Tx offTx(long now, String boot) {
        return state.tx().phase(OFF).good(null, null).clearTrial().clearFallback().done(now, boot);
    }

    /** Reads the slots in force into the record, with no commit to the overlay manager. */
    private void sync() {
        EdgesState.Phase phase = state.phase();
        if (!phase.settled()) {
            return;
        }
        EdgesPorts.Slots slots = ports.slots();
        String good = state.goodSlot();
        if (phase == ACTIVE && good != null && slots.enabled(good)) {
            return;
        }
        String enabled = slots.enabled(SLOT_A) ? SLOT_A : slots.enabled(SLOT_B) ? SLOT_B : null;
        if (enabled == null && phase == OFF && good == null) {
            return;
        }
        settled(state.tx(), slots, null, null).commit();
    }

    // ---- settling

    /** Settles an operation that did not end, from the slots. */
    private Settle settle() {
        switch (state.phase()) {
            case ENABLING:
            case VERIFYING:
                // Nothing said what the verification found: the trial is interrupted, and its body is quarantined.
                return recover(EdgesState.Outcome.INTERRUPTED);
            case ROLLING_BACK:
            case NEEDS_ROLLBACK:
                return recover(NO_OUTCOME);
            case DISABLING_OFF:
                return recoverOff();
            case NEEDS_OFF:
                return disableAll(null, null);
            case CLEANING_STRAY:
                return recoverStray();
            case DOUBT:
                return new Settle(Status.FAILED, false);
            default:
                return new Settle(Status.SETTLED, false);
        }
    }

    private Settle recover(EdgesState.Outcome unknown) {
        EdgesState.Trial trial = state.trial();
        if (trial == null) {
            // A phase of a trial with no trial: nothing is owed, and what is enabled is what is in force.
            boolean ok = settled(state.tx(), ports.slots(), null, null).clearFallback()
                    .done(ports.elapsedRealtime(), ports.bootToken()).commit();
            return new Settle(ok ? Status.SETTLED : Status.FAILED, false);
        }
        return completeRollback(trial, unknown, null);
    }

    /**
     * Puts the slot that was in force back and disables the candidate, in one counted commit, or finds that the slots are
     * already so. The outcome is recorded with the write that begins it; the answer, when there is one, is written with
     * the transition that ends it (and with the one that leaves it owed).
     */
    private Settle completeRollback(EdgesState.Trial trial, EdgesState.Outcome outcome, EdgesState.Answer answer) {
        final String boot = ports.bootToken();
        long now = ports.elapsedRealtime();
        EdgesPorts.Slots slots = ports.slots();
        String enable = trial.previous != null && slots.exists(trial.previous) && !slots.enabled(trial.previous)
                ? trial.previous : null;
        String disable = slots.enabled(trial.candidate) ? trial.candidate : null;
        if (enable == null && disable == null) {
            EdgesState.Tx tx = settled(state.tx(), slots, trial.previous, restoredBody(slots, trial.previous, trial.previousBody))
                    .clearTrial().clearFallback().done(now, boot);
            record(tx, outcome);
            boolean ok = tx.answer(answer).commit();
            return new Settle(ok ? Status.SETTLED : Status.FAILED, ok && answer != null);
        }
        if (state.activeCount(now, boot) + 1 > CHURN_LIMIT) {
            // Owed until the oldest commit leaves the window; the record keeps it, and the answer, if any, goes with it.
            EdgesState.Tx tx = state.tx().phase(NEEDS_ROLLBACK).done(now, boot);
            record(tx, outcome);
            boolean ok = tx.answer(answer).commit();
            return new Settle(Status.BUSY, ok && answer != null);
        }
        EdgesState.Tx pre = state.tx();
        record(pre, outcome);
        boolean durable = pre.phase(ROLLING_BACK).begin(now, boot).commit();
        if (!durable) {
            // An unverified shape is not left enabled for want of a write: the commit is made and counted in memory.
            state.chargeUnrecorded(now, boot);
        }
        Effect effect = transact(enable, disable, null);
        long done = ports.elapsedRealtime();
        EdgesState.Tx post = state.tx();
        record(post, outcome);
        if (effect == Effect.NONE) {
            if (durable) {
                post.pop(done, boot);
            } else {
                state.refundUnrecorded();
            }
            boolean ok = post.phase(NEEDS_ROLLBACK).answer(answer).commit();
            return new Settle(Status.FAILED, ok && answer != null);
        }
        EdgesPorts.Slots after = ports.slots();
        if (after.enabled(trial.candidate)) {
            // Changed, but not as asked: still owed, and the commit that was made stays counted.
            boolean ok = post.phase(NEEDS_ROLLBACK).done(done, boot).answer(answer).commit();
            return new Settle(Status.FAILED, ok && answer != null);
        }
        settled(post, after, trial.previous, restoredBody(after, trial.previous, trial.previousBody)).clearTrial().clearFallback()
                .done(done, boot);
        boolean ok = post.answer(answer).commit();
        return new Settle(ok ? Status.SETTLED : Status.FAILED, ok && answer != null);
    }

    /**
     * The body to record for the slot a rollback put back: the one it held, except that a flat body is recorded only when the
     * display shows it. A flat shape adds nothing to the display, so a slot whose files are empty (a hard stop that came before they
     * were written back) shows nothing of it, and what lies under the helper's overlays shows instead: an emulation of the image at a
     * lower priority is hidden by an intact flat overlay and shown through an empty one. A slot left with no body in force says
     * nothing is known of it, and the next request installs its body anew. Another body is not read here: a later check or boot
     * reads the display for it.
     */
    private String restoredBody(EdgesPorts.Slots live, String previous, String previousBody) {
        if (previous == null || previousBody == null || !live.enabled(previous)) {
            return previousBody;
        }
        try {
            EdgesRequest.Body parsed = EdgesRequest.parseBody(previousBody.split(" ", -1), 0);
            if (parsed == null || !parsed.flat()) {
                return previousBody;
            }
            EdgesVerifier.Target target = target(parsed, ports.display());
            return target != null && ports.check(target, CHECK_MILLIS).shown() ? previousBody : null;
        } catch (RuntimeException e) {
            return null;
        }
    }

    /** A disable of every slot that was sent and may or may not have reached the overlay manager. */
    private Settle recoverOff() {
        final String boot = ports.bootToken();
        final long now = ports.elapsedRealtime();
        EdgesPorts.Slots slots = ports.slots();
        String fallback = state.fallbackSlot();
        if (!any(slots)) {
            boolean ok = offTx(now, boot).commit();
            return new Settle(ok ? Status.SETTLED : Status.FAILED, false);
        }
        if (fallback != null && slots.enabled(fallback) && !slots.enabled(other(fallback))) {
            // The disable never happened, or was undone from outside: what was in force is in force.
            boolean ok = state.tx().phase(ACTIVE).good(fallback, state.fallbackBody()).clearTrial().clearFallback()
                    .done(now, boot).commit();
            return new Settle(ok ? Status.SETTLED : Status.FAILED, false);
        }
        if (!state.tx().phase(NEEDS_OFF).good(null, null).clearFallback().done(now, boot).commit()) {
            return new Settle(Status.FAILED, false);
        }
        return disableAll(null, null);
    }

    /** A cleaning of a second enabled slot that was sent and may or may not have reached the overlay manager. */
    private Settle recoverStray() {
        boolean ok = settled(state.tx(), ports.slots(), state.fallbackSlot(), state.fallbackBody()).clearFallback()
                .done(ports.elapsedRealtime(), ports.bootToken()).commit();
        return new Settle(ok ? Status.SETTLED : Status.FAILED, false);
    }

    /**
     * Disables every enabled slot in one counted commit and ends in off, never putting a slot back: nothing that was
     * recorded as a trial is kept. The answers, when there are some, go with the transition that ends it.
     */
    private Settle disableAll(EdgesState.Answer onOff, EdgesState.Answer onFailure) {
        final String boot = ports.bootToken();
        long now = ports.elapsedRealtime();
        EdgesPorts.Slots slots = ports.slots();
        if (!any(slots)) {
            boolean ok = offTx(now, boot).answer(onOff).commit();
            return new Settle(ok ? Status.SETTLED : Status.FAILED, ok && onOff != null);
        }
        if (state.activeCount(now, boot) + 1 > CHURN_LIMIT) {
            return new Settle(Status.BUSY, false);
        }
        EdgesState.Phase before = state.phase();
        String fallbackSlot = before == ACTIVE ? state.goodSlot() : null;
        String fallbackBody = before == ACTIVE ? state.goodBody() : null;
        if (!state.tx().phase(DISABLING_OFF).clearTrial().fallback(fallbackSlot, fallbackBody).begin(now, boot).commit()) {
            return new Settle(Status.FAILED, false);
        }
        Effect effect = transact(null, slots.enabled(SLOT_A) ? SLOT_A : null, slots.enabled(SLOT_B) ? SLOT_B : null);
        long done = ports.elapsedRealtime();
        if (effect == Effect.NONE) {
            EdgesState.Tx tx = state.tx().pop(done, boot).clearFallback();
            if (fallbackSlot != null) {
                tx.phase(ACTIVE);
            } else {
                tx.phase(NEEDS_OFF).good(null, null);
            }
            boolean ok = tx.answer(onFailure).commit();
            return new Settle(Status.FAILED, ok && onFailure != null);
        }
        if (any(ports.slots())) {
            boolean ok = state.tx().phase(NEEDS_OFF).good(null, null).clearFallback().done(done, boot).answer(onFailure)
                    .commit();
            return new Settle(Status.FAILED, ok && onFailure != null);
        }
        boolean ok = offTx(done, boot).answer(onOff).commit();
        return new Settle(ok ? Status.SETTLED : Status.FAILED, ok && onOff != null);
    }

    // ---- off

    private Done off(Req req) {
        if (!any(ports.slots())) {
            return offDone(req);
        }
        Done gated = gate(req, 1);
        if (gated != null) {
            return gated;
        }
        Settle settle = disableAll(req.answer("off"), req.answer("error:commit"));
        if (settle.status == Status.BUSY) {
            return Done.say("refused:busy");
        }
        if (!settle.answered) {
            return Done.UNPERSISTED;
        }
        return Done.recorded(settle.status == Status.SETTLED ? "off" : "error:commit");
    }

    /** Nothing is enabled: off ends whatever operation is recorded, with its answer. */
    private Done offDone(Req req) {
        boolean ok = offTx(ports.elapsedRealtime(), req.boot).answer(req.answer("off")).commit();
        return ok ? Done.recorded("off") : Done.UNPERSISTED;
    }

    // ---- apply

    private Done apply(Req req) {
        final String body = req.parsed.canonical();
        // What an earlier operation left owed is settled before anything is judged or changed on top of it.
        if (!state.phase().settled()) {
            Settle settle = settle();
            if (settle.status == Status.BUSY) {
                return Done.say("refused:busy");
            }
            if (settle.status == Status.FAILED) {
                return Done.say("error:commit");
            }
            sync();
        }
        // A duplicate of what is in force only verifies; when the state does not hold the apply commits as new. What is in
        // force and shown is verified before the quarantine is asked: the quarantine says of a body that its trials failed or were
        // cut short, and a shape that the overlay manager put in force at boot (the takeover) is shown whatever they said.
        EdgesVerifier.Target target = target(req.parsed.body, ports.display());
        EdgesPorts.Slots slots = ports.slots();
        EdgesVerifier.Result held = target == null ? null : holds(slots, body, target);
        if (held != null && held.shown()) {
            return Done.say("applied");
        }
        // The settling can have quarantined this very body (the trial it ended was this body's): it is refused now.
        if (state.quarantined(body, ports.fingerprint(), req.boot)) {
            return Done.say("refused:quarantined");
        }
        if (target == null) {
            return Done.say("refused:range");
        }
        if (held.inconclusive()) {
            return Done.say("refused:range");
        }
        if (slots.enabled(SLOT_A) && slots.enabled(SLOT_B)) {
            Done cleaned = cleanStray(req, body);
            if (cleaned != null) {
                return cleaned;
            }
            target = target(req.parsed.body, ports.display());
            if (target == null) {
                return Done.say("refused:range");
            }
            held = holds(ports.slots(), body, target);
            if (held.shown()) {
                return Done.say("applied");
            }
            if (held.inconclusive()) {
                return Done.say("refused:range");
            }
        }
        return install(req, body);
    }

    /**
     * Two slots are enabled, which an outside change did: the slot that is not in force is disabled, in a commit of its
     * own, so that no slot that is enabled is ever removed. Null when the apply goes on.
     */
    private Done cleanStray(Req req, String body) {
        boolean repairing = state.phase() == ACTIVE && state.goodSlot() != null && body.equals(state.goodBody());
        Done gated = gate(req, repairing ? 1 : 3);
        if (gated != null) {
            return gated;
        }
        EdgesPorts.Slots slots = ports.slots();
        if (!(slots.enabled(SLOT_A) && slots.enabled(SLOT_B))) {
            return null;
        }
        final EdgesState.Phase before = state.phase();
        String good = state.goodSlot();
        String keep = before == ACTIVE && good != null && slots.enabled(good) ? good : SLOT_A;
        String keepBody = before == ACTIVE && keep.equals(good) ? state.goodBody() : null;
        long now = ports.elapsedRealtime();
        if (!state.tx().phase(CLEANING_STRAY).fallback(keep, keepBody).begin(now, req.boot).commit()) {
            return Done.UNPERSISTED;
        }
        Effect effect = transact(null, other(keep), null);
        long done = ports.elapsedRealtime();
        if (effect == Effect.NONE) {
            boolean ok = state.tx().phase(before).clearFallback().pop(done, req.boot).answer(req.answer("error:commit"))
                    .commit();
            return ok ? Done.recorded("error:commit") : Done.UNPERSISTED;
        }
        if (!settled(state.tx(), ports.slots(), keep, keepBody).clearFallback().done(done, req.boot).commit()) {
            return Done.UNPERSISTED;
        }
        return null;
    }

    /** Puts a new shape in force: slots, trial, commit, verification, then promotion or rollback. */
    private Done install(Req req, String body) {
        Done gated = gate(req, 2);
        if (gated != null) {
            return gated;
        }
        // The display can change its mode while the commit waits for its budget: the shape is for the mode it has now.
        EdgesVerifier.Target target = target(req.parsed.body, ports.display());
        if (target == null) {
            return Done.say("refused:range");
        }
        // The slots are read again: the wait for the budget can be long.
        EdgesPorts.Slots slots = ports.slots();
        if (slots.enabled(SLOT_A) && slots.enabled(SLOT_B)) {
            return Done.say("error:commit");
        }
        final EdgesState.Phase before = state.phase();
        String recorded = before == ACTIVE ? state.goodSlot() : null;
        String good = recorded != null && slots.enabled(recorded) ? recorded
                : slots.enabled(SLOT_A) ? SLOT_A : slots.enabled(SLOT_B) ? SLOT_B : null;
        String goodBody = good != null && good.equals(recorded) ? state.goodBody() : null;
        String candidate = good == null ? SLOT_A : other(good);
        try {
            // The candidate is not enabled here, so removing it changes nothing that is shown.
            if (slots.exists(candidate)) {
                ports.unregister(candidate);
            }
            ports.register(candidate, target.shape());
        } catch (EdgesPorts.EdgesException e) {
            return Done.say("error:commit");
        }
        long now = ports.elapsedRealtime();
        EdgesState.Trial trial = new EdgesState.Trial(candidate, body, req.parsed.id, good, goodBody, NO_OUTCOME);
        if (!state.tx().phase(ENABLING).trial(trial).begin(now, req.boot).commit()) {
            return Done.UNPERSISTED;
        }
        // The listener is registered before the commit, so that no display change after it is missed.
        EdgesPorts.Verification verification = ports.beginVerification();
        EdgesVerifier.Result result;
        try {
            Effect effect = transact(candidate, good, null);
            long done = ports.elapsedRealtime();
            if (effect == Effect.NONE) {
                boolean ok = state.tx().phase(before).clearTrial().pop(done, req.boot)
                        .answer(req.answer("error:commit")).commit();
                return ok ? Done.recorded("error:commit") : Done.UNPERSISTED;
            }
            if (!ports.slots().enabled(candidate)) {
                // Changed, but the candidate is not enabled: what changed is put back, and the request failed.
                return finish(req, trial, EdgesState.Outcome.INCONCLUSIVE, "error:commit");
            }
            // The record that the candidate is enabled and being verified; the verification goes on without it.
            state.tx().phase(VERIFYING).done(done, req.boot).commit();
            result = verification.await(target, VERIFY_MILLIS);
        } finally {
            verification.close();
        }
        if (result.shown()) {
            boolean ok = state.tx().phase(ACTIVE).good(candidate, body).clearTrial().clearFallback()
                    .done(ports.elapsedRealtime(), req.boot).answer(req.answer("applied")).commit();
            if (ok) {
                return Done.recorded("applied");
            }
            // Promoted in the overlay manager, not on record: not the body's fault, and it is not left enabled.
            return finish(req, trial, EdgesState.Outcome.INCONCLUSIVE, "error:commit");
        }
        // A body that fails on the display is quarantined; one that has no verdict, because the display changed its mode, is not.
        return result.failed() ? finish(req, trial, EdgesState.Outcome.FAILED, "error:verify")
                : finish(req, trial, EdgesState.Outcome.INCONCLUSIVE, "refused:range");
    }

    /** Rolls the trial back and answers {@code answered} with the transition that ends it. */
    private Done finish(Req req, EdgesState.Trial trial, EdgesState.Outcome outcome, String answered) {
        Settle settle = completeRollback(trial, outcome, req.answer(answered));
        return settle.answered ? Done.recorded(answered) : Done.UNPERSISTED;
    }
}
