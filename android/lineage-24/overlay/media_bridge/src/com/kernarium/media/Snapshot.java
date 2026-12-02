// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.util.Arrays;

/**
 * The chosen media session as the platform gave it at one instant, with every number clamped to
 * what the wire says and every text already cut. The platform's values are an application's: the
 * constructor is the first of the two places that bound them (the host bounds them again).
 */
final class Snapshot {
    /** The owning application's package; a valid package name. */
    final String packageName;
    /** Android's PlaybackState code, 0 to 11. */
    final int state;
    /** Where the playback is now in milliseconds, or -1 when the session does not say. */
    final long positionMs;
    final float speed;
    /** Android's PlaybackState actions bitmask. */
    final long actions;
    final int usage;
    final int contentType;
    /** 1 local, 2 remote, 0 when the session says neither. */
    final int playbackType;
    final byte[] title;
    final byte[] artist;
    final byte[] album;
    /** The track's length in milliseconds, or -1 when unknown. */
    final long durationMs;
    /** Names the picture: two snapshots with equal keys have the same picture. Null for none. */
    final Object artworkKey;
    /** What {@link Bridge.Platform#dispatch} needs to reach the session; opaque here. */
    final Object handle;

    Snapshot(String packageName, int state, long positionMs, float speed, long actions, int usage,
            int contentType, int playbackType, CharSequence title, CharSequence artist,
            CharSequence album, long durationMs, Object artworkKey, Object handle) {
        if (!Protocol.isPackageName(packageName)) {
            throw new IllegalArgumentException("not a package name");
        }
        this.packageName = packageName;
        this.state = state >= 0 && state <= Protocol.MAX_STATE ? state : 0;
        this.positionMs = positionMs < 0 ? -1 : Math.min(positionMs, Protocol.MAX_MS);
        this.speed = clampSpeed(speed);
        this.actions = actions;
        this.usage = usage >= 0 && usage <= 0xFFFF ? usage : 0;
        this.contentType = contentType >= 0 && contentType <= 0xFFFF ? contentType : 0;
        this.playbackType = playbackType == 1 || playbackType == 2 ? playbackType : 0;
        this.title = Utf8.cut(title, Protocol.MAX_STRING_BYTES);
        this.artist = Utf8.cut(artist, Protocol.MAX_STRING_BYTES);
        this.album = Utf8.cut(album, Protocol.MAX_STRING_BYTES);
        this.durationMs = durationMs <= 0 ? -1 : Math.min(durationMs, Protocol.MAX_MS);
        this.artworkKey = artworkKey;
        this.handle = handle;
    }

    private Snapshot(Snapshot from, long positionMs) {
        this.packageName = from.packageName;
        this.state = from.state;
        this.positionMs = positionMs;
        this.speed = from.speed;
        this.actions = from.actions;
        this.usage = from.usage;
        this.contentType = from.contentType;
        this.playbackType = from.playbackType;
        this.title = from.title;
        this.artist = from.artist;
        this.album = from.album;
        this.durationMs = from.durationMs;
        this.artworkKey = from.artworkKey;
        this.handle = from.handle;
    }

    /**
     * The same snapshot with another position: where the playback is at a later time, from the moment the snapshot
     * was read to {@code laterMs}. A position that is unknown stays unknown; one that advances moves at the speed of
     * the session, and never past the end of the track or before its start.
     */
    Snapshot movedOn(long sinceMs, long laterMs) {
        if (positionMs < 0 || !advances() || laterMs <= sinceMs) {
            return this;
        }
        long limit = durationMs > 0 ? durationMs : Protocol.MAX_MS;
        long moved = positionMs + (long) ((laterMs - sinceMs) * (double) speed);
        return new Snapshot(this, Math.max(0, Math.min(moved, limit)));
    }

    private static float clampSpeed(float speed) {
        if (Float.isNaN(speed)) {
            return 0f;
        }
        return Math.max(-Protocol.MAX_SPEED, Math.min(Protocol.MAX_SPEED, speed));
    }

    /** The states in which the session plays, waits for its media or skips: the host's own set. */
    static boolean isPlayingState(int state) {
        return state == 3 || state == 4 || state == 5 || state == 6 || state == 8
                || state == 9 || state == 10 || state == 11;
    }

    /** The states in which the position moves by itself: playing, fast forwarding and rewinding. */
    static boolean advancesState(int state) {
        return state == 3 || state == 4 || state == 5;
    }

    boolean isPlaying() {
        return isPlayingState(state);
    }

    boolean advances() {
        return advancesState(state);
    }

    /** Whether everything but the position, and the picture's key, is the same. */
    boolean sameFacts(Snapshot other) {
        return packageName.equals(other.packageName) && state == other.state
                && Float.compare(speed, other.speed) == 0 && actions == other.actions
                && usage == other.usage && contentType == other.contentType
                && playbackType == other.playbackType && Arrays.equals(title, other.title)
                && Arrays.equals(artist, other.artist) && Arrays.equals(album, other.album)
                && durationMs == other.durationMs;
    }
}
