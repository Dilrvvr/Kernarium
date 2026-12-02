// SPDX-License-Identifier: GPL-2.0-or-later
package android.media.session;

/** Stand-in shaped after the platform's PlaybackState, scripted by its constructor. */
public final class PlaybackState {
    public final int state;
    public final long position;
    public final long updateTime;
    public final float speed;
    public final long actions;

    public PlaybackState(int state, long position, long updateTime, float speed, long actions) {
        this.state = state;
        this.position = position;
        this.updateTime = updateTime;
        this.speed = speed;
        this.actions = actions;
    }

    public int getState() {
        return state;
    }

    public long getPosition() {
        return position;
    }

    public long getLastPositionUpdateTime() {
        return updateTime;
    }

    public float getPlaybackSpeed() {
        return speed;
    }

    public long getActions() {
        return actions;
    }
}
