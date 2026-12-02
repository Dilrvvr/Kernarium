// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Durable storage that survives a "killed" process: the test keeps it and builds a new engine over it. It keeps what
 * is on the disk and what the process reads (the cache), which differ only after a commit that failed with the file
 * already replaced: the process goes on with what it had, and a restart reads the disk.
 */
final class MemoryStore implements EdgesState.Store {
    /** What the file holds. */
    final Map<String, String> disk = new HashMap<>();
    /** What the process reads. */
    final Map<String, String> cache = new HashMap<>();
    /** The number of writes so far. */
    int commits;
    /** Stops the process after the effect (see {@link Killer}) of a write that has reached the disk; null for never. */
    Killer killer;
    /** Throw {@link FakePorts.Crash} after this write has reached the store (1 = the first); 0 for never. */
    int crashAfterCommit;
    /** The process is killed right after the write that fails with the file replaced (see {@link #failAfterRename}). */
    boolean killOnAmbiguous;
    /** Make writes fail (return false) from this one on; 0 for never. */
    int failFromCommit;
    /** Make this one write fail (return false), by its number; 0 for none. */
    int failCommit;
    /** The write, by number, that fails after the disk has the new state: the directory sync failing after the rename. */
    int failAfterRename;
    /** Make the writes that set this key fail (return false), whichever the number of the write; null for none. */
    String failWhenKey;
    boolean unreadable;
    /** Every write, with how it went, for a test that has to be understood when it fails. */
    final List<String> writes = new ArrayList<>();
    /** Whether the disk holds a write that failed: the process reads what the disk does not hold until a write succeeds. */
    boolean ambiguous;

    @Override
    public String get(String key) {
        return cache.get(key);
    }

    @Override
    public boolean unreadable() {
        return unreadable;
    }

    /** A new process: it reads what the disk holds. */
    void reload() {
        cache.clear();
        cache.putAll(disk);
    }

    @Override
    public boolean commit(Map<String, String> updates) {
        commits++;
        writes.add("write " + commits + " " + updates.getOrDefault("phase", "-") + " " + new java.util.TreeSet<>(updates.keySet()));
        if (failFromCommit != 0 && commits >= failFromCommit || commits == failCommit) {
            writes.add("  failed");
            return false;
        }
        if (failWhenKey != null && updates.containsKey(failWhenKey)) {
            writes.add("  failed");
            return false;
        }
        // A write is the whole snapshot of what the process reads, with the updates: what a file store writes.
        Map<String, String> next = new HashMap<>(cache);
        apply(next, updates);
        disk.clear();
        disk.putAll(next);
        if (commits == failAfterRename) {
            failAfterRename = 0;
            writes.add("  failed after the rename");
            ambiguous = true;
            if (killOnAmbiguous) {
                throw new FakePorts.Crash();
            }
            return false;
        }
        cache.clear();
        cache.putAll(next);
        ambiguous = false;
        unreadable = false;
        if (killer != null) {
            String outcome = updates.get("trial.outcome");
            killer.effect("store " + updates.getOrDefault("phase", "-") + (outcome == null ? "" : " " + outcome));
        }
        if (crashAfterCommit != 0 && commits == crashAfterCommit) {
            throw new FakePorts.Crash();
        }
        return true;
    }

    private static void apply(Map<String, String> into, Map<String, String> updates) {
        for (Map.Entry<String, String> entry : updates.entrySet()) {
            if (entry.getValue() == null) {
                into.remove(entry.getKey());
            } else {
                into.put(entry.getKey(), entry.getValue());
            }
        }
    }
}
