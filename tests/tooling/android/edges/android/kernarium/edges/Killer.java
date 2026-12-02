// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

/**
 * Stops the process after the Nth effect that the logic has outside itself, counting the store's writes and the
 * platform's changes together, in the order they happen: the places a kill can land.
 */
final class Killer {
    /** The effects so far. */
    int effects;
    /** Kill after this effect (1 = the first); 0 for never. */
    int killAfter;
    /** Kill after the first effect that is this: "store PHASE [OUTCOME]", "commit +a -b", "answer LINE"; null for none. */
    String killOn;
    /** What the effect that was killed on was. */
    String killedOn;
    /** Every effect, in order. */
    final java.util.List<String> trace = new java.util.ArrayList<>();

    void effect(String what) {
        effects++;
        trace.add(what);
        if (killAfter != 0 && effects == killAfter || killOn != null && what.startsWith(killOn)) {
            killAfter = 0;
            killOn = null;
            killedOn = what;
            throw new FakePorts.Crash();
        }
    }
}
