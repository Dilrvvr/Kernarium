// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * The helper's durable state, one snapshot in device-protected storage, as an explicit phase and what the phase needs.
 *
 * <p>A phase says what the helper is in the middle of, so that a process that dies at any step leaves what the next
 * start reconciles from: {@link Phase#ACTIVE} and {@link Phase#OFF} are settled; the others are an operation that
 * did not end, or work that is owed. Every move between phases, and the answer the move completes, is one
 * {@link Tx}: a write that reaches storage whole or not at all.
 *
 * <p>The ledger counts the commits that change what the display shows, by one rule: before a commit is sent to the
 * overlay manager one entry is written for it (an in-flight entry), and when the commit has returned the entry takes
 * the time it ended at; an entry is removed only when the overlay manager refused the commit and the slots show that it
 * changed nothing. A commit that cannot be recorded first is still counted, in memory, until a later write carries it.
 * A boot starts an empty ledger.
 */
final class EdgesState {
    /** All-or-nothing writes: a null value removes the key. Returns whether the write reached storage. */
    interface Store {
        String get(String key);

        boolean commit(Map<String, String> updates);

        /** Whether the storage holds a record that could not be read, which is not the same as holding none. */
        default boolean unreadable() {
            return false;
        }
    }

    /** What the helper is in the middle of. */
    enum Phase {
        /** Settled: no shape is in force. */
        OFF,
        /** Settled: the slot in force, with the body it was verified for when that is known. */
        ACTIVE,
        /** A candidate is being enabled; the commit may or may not have reached the overlay manager. */
        ENABLING,
        /** The candidate is enabled and is being verified. */
        VERIFYING,
        /** The commit that puts the slot in force back (or disables the candidate) may or may not have been sent. */
        ROLLING_BACK,
        /** The candidate is owed a rollback that has not been done. */
        NEEDS_ROLLBACK,
        /** A commit that disables every enabled slot may or may not have been sent; no trial is recorded any more. */
        DISABLING_OFF,
        /** Every enabled slot is owed a disable; nothing is to be enabled again. */
        NEEDS_OFF,
        /** A commit that disables a second enabled slot, which an outside change left, may or may not have been sent. */
        CLEANING_STRAY,
        /** The record could not be understood; treated as owed an off. */
        DOUBT;

        boolean settled() {
            return this == OFF || this == ACTIVE;
        }

        static Phase parse(String text) {
            if (text == null) {
                return OFF;
            }
            try {
                return valueOf(text);
            } catch (IllegalArgumentException e) {
                return DOUBT;
            }
        }
    }

    /**
     * What a verification said of a trial's body, recorded before the helper acts on it. Quarantine is part of
     * recording it: a body that failed, or whose trial was interrupted, is quarantined in the write that records that.
     */
    enum Outcome {
        NONE, FAILED, INCONCLUSIVE, INTERRUPTED;

        boolean quarantines() {
            return this == FAILED || this == INTERRUPTED;
        }

        static Outcome parse(String text) {
            if (text == null) {
                return NONE;
            }
            try {
                return valueOf(text);
            } catch (IllegalArgumentException e) {
                return NONE;
            }
        }
    }

    /** A shape being put in force: recorded before the enable, cleared when it is promoted or rolled back. */
    static final class Trial {
        final String candidate;
        /** The canonical body. */
        final String body;
        final String id;
        /** The slot that was in force and its body, or null for none. */
        final String previous;
        final String previousBody;
        final Outcome outcome;

        Trial(String candidate, String body, String id, String previous, String previousBody, Outcome outcome) {
            this.candidate = candidate;
            this.body = body;
            this.id = id;
            this.previous = previous;
            this.previousBody = previousBody;
            this.outcome = outcome;
        }
    }

    /** The final answer to a request, as the property carries it. */
    static final class Answer {
        final String id;
        final String line;
        final String boot;

        Answer(String id, String line, String boot) {
            this.id = id;
            this.line = line;
            this.boot = boot;
        }
    }

    /** The commits that change the enabled shape in a rolling window of this length are counted. */
    static final long CHURN_WINDOW_MILLIS = 10L * 60 * 1000;
    /** The bodies kept in the quarantine: the oldest is dropped for a new one past this. */
    static final int QUARANTINE_CAP = 8;

    private static final String PHASE = "phase";
    private static final String GOOD_SLOT = "good.slot";
    private static final String GOOD_BODY = "good.body";
    private static final String TRIAL_CANDIDATE = "trial.candidate";
    private static final String TRIAL_BODY = "trial.body";
    private static final String TRIAL_ID = "trial.id";
    private static final String TRIAL_PREVIOUS = "trial.previous";
    private static final String TRIAL_PREVIOUS_BODY = "trial.previousBody";
    private static final String TRIAL_OUTCOME = "trial.outcome";
    /** The slot to put back, and its body, when an off or a cleaning does not reach the overlay manager. */
    private static final String FALLBACK_SLOT = "fallback.slot";
    private static final String FALLBACK_BODY = "fallback.body";
    private static final String LEDGER_BOOT = "ledger.boot";
    private static final String LEDGER_COMMITS = "ledger.commits";
    private static final String LEDGER_IN_FLIGHT = "ledger.inFlight";
    /** The quarantine: a row per body (the SHA-256 of its canonical text), the order they came in, the image they are for. */
    private static final String QUARANTINE = "quarantine.";
    private static final String QUARANTINE_ORDER = "quarantine.order";
    private static final String QUARANTINE_FINGERPRINT = "quarantine.fingerprint";
    /** The request id the helper last answered finally, its answer line and the boot it was answered in. */
    private static final String ANSWERED_ID = "answered.id";
    private static final String ANSWERED_LINE = "answered.line";
    private static final String ANSWERED_BOOT = "answered.boot";
    /** The boot whose shape the helper took over from the overlay manager (see {@link EdgesEngine}); an older helper ignores the key. */
    private static final String ADOPTED_BOOT = "adopted.boot";
    /**
     * The request the helper took and has not answered finally, and the boot it took it in: on record before the first effect
     * of the request, so that the next boot, which finds the request in the key, does not do it again over its own shape (the
     * takeover retires it). An older helper ignores the keys.
     */
    private static final String IN_PROGRESS_ID = "inprogress.id";
    private static final String IN_PROGRESS_BOOT = "inprogress.boot";

    private final Store store;
    /** Commits that were made without a record that reached storage, and the boot they were made in. */
    private final List<Long> unrecorded = new ArrayList<>();
    private String unrecordedBoot;

    EdgesState(Store store) {
        this.store = store;
    }

    boolean unreadable() {
        return store.unreadable();
    }

    Phase phase() {
        return Phase.parse(store.get(PHASE));
    }

    /** The slot in force, or null. */
    String goodSlot() {
        return store.get(GOOD_SLOT);
    }

    /** The canonical body the slot in force was built from, or null when it is not known. */
    String goodBody() {
        return store.get(GOOD_BODY);
    }

    Trial trial() {
        String candidate = store.get(TRIAL_CANDIDATE);
        if (candidate == null) {
            return null;
        }
        return new Trial(candidate, store.get(TRIAL_BODY), store.get(TRIAL_ID), store.get(TRIAL_PREVIOUS),
                store.get(TRIAL_PREVIOUS_BODY), Outcome.parse(store.get(TRIAL_OUTCOME)));
    }

    String fallbackSlot() {
        return store.get(FALLBACK_SLOT);
    }

    String fallbackBody() {
        return store.get(FALLBACK_BODY);
    }

    /** The request id the helper last answered finally, and the answer line, or null. */
    String answeredId() {
        return store.get(ANSWERED_ID);
    }

    String answeredLine() {
        return store.get(ANSWERED_LINE);
    }

    /** The boot the last final answer was given in: its line is only restored in that boot. */
    String answeredBoot() {
        return store.get(ANSWERED_BOOT);
    }

    /** The boot in which the overlay manager's step was taken over, or null. */
    String adoptedBoot() {
        return store.get(ADOPTED_BOOT);
    }

    /** The id of the request that was taken and not answered finally, or null. */
    String inProgressId() {
        return store.get(IN_PROGRESS_ID);
    }

    /** The boot that request was taken in. */
    String inProgressBoot() {
        return store.get(IN_PROGRESS_BOOT);
    }

    // ---- the quarantine

    /**
     * Whether the canonical body is refused: the first failure of a body refuses it for the rest of that boot; a second,
     * under the same build fingerprint, until the fingerprint changes. The body is told apart by its whole text.
     */
    boolean quarantined(String body, String fingerprint, String boot) {
        if (body == null || !fingerprint.equals(store.get(QUARANTINE_FINGERPRINT))) {
            return false;
        }
        String entry = store.get(QUARANTINE + EdgesRequest.sha256(body));
        if (entry == null) {
            return false;
        }
        String[] parts = entry.split(",", 2);
        return parts.length == 2 && (parseCount(parts[0]) >= 2 || parts[1].equals(boot));
    }

    /** How many bodies the quarantine holds. */
    int quarantineSize() {
        return quarantineOrder().size();
    }

    private List<String> quarantineOrder() {
        String text = store.get(QUARANTINE_ORDER);
        List<String> order = new ArrayList<>();
        if (text != null && !text.isEmpty()) {
            order.addAll(Arrays.asList(text.split(",")));
        }
        return order;
    }

    private static int parseCount(String text) {
        try {
            return Integer.parseInt(text);
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    // ---- the ledger

    /** What a ledger holds for one boot: the times of its commits, the last of which may still be in flight. */
    private static final class Entries {
        final String boot;
        final List<Long> times = new ArrayList<>();
        boolean inFlight;

        Entries(String boot) {
            this.boot = boot;
        }
    }

    private Entries load(String boot) {
        Entries entries = new Entries(boot);
        if (boot.equals(store.get(LEDGER_BOOT))) {
            String text = store.get(LEDGER_COMMITS);
            if (text != null && !text.isEmpty()) {
                for (String part : text.split(",")) {
                    try {
                        entries.times.add(Long.parseLong(part));
                    } catch (NumberFormatException e) {
                        // The class writes only numbers: a part that is not one is not an entry.
                        continue;
                    }
                }
            }
            entries.inFlight = "1".equals(store.get(LEDGER_IN_FLIGHT)) && !entries.times.isEmpty();
        }
        return entries;
    }

    /** The unrecorded commits of this boot join the entries after the in-flight one, which they end. */
    private void fold(Entries entries) {
        if (unrecorded.isEmpty() || !entries.boot.equals(unrecordedBoot)) {
            return;
        }
        if (entries.inFlight) {
            int last = entries.times.size() - 1;
            entries.times.set(last, Math.max(entries.times.get(last), unrecorded.get(0)));
            entries.inFlight = false;
        }
        entries.times.addAll(unrecorded);
    }

    private static void prune(Entries entries, long now) {
        List<Long> kept = new ArrayList<>();
        for (int i = 0; i < entries.times.size(); i++) {
            boolean tail = i == entries.times.size() - 1;
            if (now - entries.times.get(i) < CHURN_WINDOW_MILLIS || (tail && entries.inFlight)) {
                kept.add(entries.times.get(i));
            }
        }
        entries.times.clear();
        entries.times.addAll(kept);
    }

    /**
     * The entries in the window. A commit still in flight counts however old its entry is: its entry is the time it was
     * sent, and the change it made is later, so only the write that ends it lets it leave the window.
     */
    private List<Long> active(long now, String boot) {
        Entries entries = load(boot);
        fold(entries);
        List<Long> out = new ArrayList<>();
        for (int i = 0; i < entries.times.size(); i++) {
            long time = entries.times.get(i);
            boolean inFlight = entries.inFlight && i == entries.times.size() - 1;
            if (time <= now && (inFlight || now - time < CHURN_WINDOW_MILLIS)) {
                out.add(time);
            }
        }
        return out;
    }

    /** How many commits the window holds in this boot, the ones in flight and the ones not yet recorded included. */
    int activeCount(long now, String boot) {
        return active(now, boot).size();
    }

    /** The time of the last commit in the window, or -1 for none. */
    long lastCommit(long now, String boot) {
        long last = -1;
        for (long time : active(now, boot)) {
            last = Math.max(last, time);
        }
        return last;
    }

    /** The time of the oldest commit in the window, or -1 for none. */
    long oldestActive(long now, String boot) {
        long oldest = -1;
        for (long time : active(now, boot)) {
            if (oldest < 0 || time < oldest) {
                oldest = time;
            }
        }
        return oldest;
    }

    /** Counts a commit that is about to be made with no record of it in storage, until a write carries it. */
    void chargeUnrecorded(long now, String boot) {
        if (!boot.equals(unrecordedBoot)) {
            unrecorded.clear();
            unrecordedBoot = boot;
        }
        unrecorded.add(now);
    }

    /** Takes back the last commit that was counted without a record: the overlay manager refused it and changed nothing. */
    void refundUnrecorded() {
        if (!unrecorded.isEmpty()) {
            unrecorded.remove(unrecorded.size() - 1);
        }
    }

    // ---- writes

    Tx tx() {
        return new Tx();
    }

    /** One write: what a move between phases changes, all or nothing. */
    final class Tx {
        private final Map<String, String> updates = new HashMap<>();
        private Entries ledger;
        private List<String> order;
        private boolean foldedUnrecorded;

        Tx phase(Phase phase) {
            updates.put(PHASE, phase.name());
            return this;
        }

        /** The slot in force and its body (null when unknown), or no slot. */
        Tx good(String slot, String body) {
            updates.put(GOOD_SLOT, slot);
            updates.put(GOOD_BODY, body);
            return this;
        }

        Tx trial(Trial trial) {
            updates.put(TRIAL_CANDIDATE, trial.candidate);
            updates.put(TRIAL_BODY, trial.body);
            updates.put(TRIAL_ID, trial.id);
            updates.put(TRIAL_PREVIOUS, trial.previous);
            updates.put(TRIAL_PREVIOUS_BODY, trial.previousBody);
            updates.put(TRIAL_OUTCOME, trial.outcome == Outcome.NONE ? null : trial.outcome.name());
            return this;
        }

        Tx clearTrial() {
            updates.put(TRIAL_CANDIDATE, null);
            updates.put(TRIAL_BODY, null);
            updates.put(TRIAL_ID, null);
            updates.put(TRIAL_PREVIOUS, null);
            updates.put(TRIAL_PREVIOUS_BODY, null);
            updates.put(TRIAL_OUTCOME, null);
            return this;
        }

        /** What an off or a cleaning that does not reach the overlay manager puts back. */
        Tx fallback(String slot, String body) {
            updates.put(FALLBACK_SLOT, slot);
            updates.put(FALLBACK_BODY, body);
            return this;
        }

        Tx clearFallback() {
            return fallback(null, null);
        }

        /**
         * Records what the verification said of the recorded trial, and with it the quarantine of a body that failed
         * or whose trial was interrupted. Records nothing again for a trial that has an outcome.
         */
        Tx outcome(Trial trial, Outcome outcome, String fingerprint, String boot) {
            if (trial.outcome != Outcome.NONE || outcome == Outcome.NONE) {
                return this;
            }
            updates.put(TRIAL_OUTCOME, outcome.name());
            if (outcome.quarantines() && trial.body != null) {
                quarantine(trial.body, fingerprint, boot);
            }
            return this;
        }

        private void quarantine(String body, String fingerprint, String boot) {
            if (order == null) {
                order = quarantineOrder();
            }
            boolean sameImage = fingerprint.equals(store.get(QUARANTINE_FINGERPRINT));
            if (!sameImage) {
                for (String key : order) {
                    updates.put(QUARANTINE + key, null);
                }
                order.clear();
                updates.put(QUARANTINE_FINGERPRINT, fingerprint);
            }
            String key = EdgesRequest.sha256(body);
            int failures = 1;
            String entry = sameImage ? store.get(QUARANTINE + key) : null;
            if (entry != null) {
                failures = parseCount(entry.split(",", 2)[0]) + 1;
            }
            updates.put(QUARANTINE + key, failures + "," + boot);
            order.remove(key);
            order.add(key);
            while (order.size() > QUARANTINE_CAP) {
                updates.put(QUARANTINE + order.remove(0), null);
            }
        }

        /** A commit is about to be sent: an in-flight entry at {@code now}, after the one that was in flight is ended. */
        Tx begin(long now, String boot) {
            Entries entries = ledger(boot);
            end(entries, now);
            entries.times.add(now);
            entries.inFlight = true;
            return this;
        }

        /** The commit in flight returned, or an interrupted one is given up: its entry takes the time it ended at. */
        Tx done(long now, String boot) {
            end(ledger(boot), now);
            return this;
        }

        /** The commit in flight was refused and changed nothing: its entry goes. */
        Tx pop(long now, String boot) {
            Entries entries = ledger(boot);
            if (entries.inFlight && !entries.times.isEmpty()) {
                entries.times.remove(entries.times.size() - 1);
            }
            entries.inFlight = false;
            prune(entries, now);
            return this;
        }

        private void end(Entries entries, long now) {
            if (entries.inFlight && !entries.times.isEmpty()) {
                int last = entries.times.size() - 1;
                entries.times.set(last, Math.max(entries.times.get(last), now));
            }
            entries.inFlight = false;
            prune(entries, now);
        }

        private Entries ledger(String boot) {
            if (ledger == null) {
                ledger = load(boot);
                fold(ledger);
                foldedUnrecorded = !unrecorded.isEmpty() && boot.equals(unrecordedBoot);
            }
            return ledger;
        }

        /** The overlay manager's step of this boot is taken over in this write. */
        Tx adopted(String boot) {
            updates.put(ADOPTED_BOOT, boot);
            return this;
        }

        /** A request is taken: it is on record before anything is done for it. */
        Tx inProgress(String id, String boot) {
            updates.put(IN_PROGRESS_ID, id);
            updates.put(IN_PROGRESS_BOOT, boot);
            return this;
        }

        /**
         * A request of an earlier boot that was taken and not answered is given up: its id is the last answered one, with no
         * answer line, so that a notification of the key that still holds it is not taken for a new request.
         */
        Tx retire(String id, String boot) {
            updates.put(ANSWERED_ID, id);
            updates.put(ANSWERED_LINE, null);
            updates.put(ANSWERED_BOOT, boot);
            updates.put(IN_PROGRESS_ID, null);
            updates.put(IN_PROGRESS_BOOT, null);
            return this;
        }

        Tx answer(Answer answer) {
            if (answer != null) {
                updates.put(ANSWERED_ID, answer.id);
                updates.put(ANSWERED_LINE, answer.line);
                updates.put(ANSWERED_BOOT, answer.boot);
                // the final answer ends the request that was on record
                updates.put(IN_PROGRESS_ID, null);
                updates.put(IN_PROGRESS_BOOT, null);
            }
            return this;
        }

        /** Writes it; true when it reached storage, in which case the commits that were counted unrecorded are recorded. */
        boolean commit() {
            if (ledger != null) {
                updates.put(LEDGER_BOOT, ledger.times.isEmpty() ? null : ledger.boot);
                updates.put(LEDGER_COMMITS, ledger.times.isEmpty() ? null : join(ledger.times));
                updates.put(LEDGER_IN_FLIGHT, ledger.inFlight ? "1" : null);
            }
            if (order != null) {
                updates.put(QUARANTINE_ORDER, order.isEmpty() ? null : String.join(",", order));
            }
            boolean written = store.commit(updates);
            if (written && foldedUnrecorded) {
                unrecorded.clear();
            }
            return written;
        }

        private String join(List<Long> times) {
            StringBuilder out = new StringBuilder();
            for (int i = 0; i < times.size(); i++) {
                out.append(i == 0 ? "" : ",").append(times.get(i));
            }
            return out.toString();
        }
    }
}
