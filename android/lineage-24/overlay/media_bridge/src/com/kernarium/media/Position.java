// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

/** Where a session's playback is at the moment the tool reads it. */
final class Position {
    private Position() {}

    /**
     * The position the session reported, carried forward to now at its speed while it advances.
     *
     * @param positionMs the session's position when it was updated, or -1 when it has none
     * @param updatedAtMs Android's elapsed real time of that update, or 0 when the session has none
     * @param nowMs Android's elapsed real time now
     * @param speed the session's playback speed
     * @param advances whether the state moves the position (playing, fast forwarding, rewinding)
     * @param durationMs the track's length, or -1
     * @return a position from 0 to the duration (or {@link Protocol#MAX_MS}), or -1 when unknown.
     *         The carry is at most {@link Protocol#MAX_CARRY_MS}, so an update time that an
     *         application forged cannot throw the figure far.
     */
    static long now(long positionMs, long updatedAtMs, long nowMs, float speed, boolean advances,
            long durationMs) {
        if (positionMs < 0) {
            return -1;
        }
        long base = Math.min(positionMs, Protocol.MAX_MS);
        long carried = 0;
        if (advances && updatedAtMs > 0 && nowMs > updatedAtMs && !Float.isNaN(speed)) {
            long elapsed = Math.min(nowMs - updatedAtMs, Protocol.MAX_CARRY_MS);
            float bounded = Math.max(-Protocol.MAX_SPEED, Math.min(Protocol.MAX_SPEED, speed));
            carried = (long) (elapsed * (double) bounded);
        }
        long limit = durationMs > 0 ? Math.min(durationMs, Protocol.MAX_MS) : Protocol.MAX_MS;
        return Math.max(0, Math.min(base + carried, limit));
    }
}
