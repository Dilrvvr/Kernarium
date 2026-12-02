// SPDX-License-Identifier: GPL-2.0-or-later
package android.media.session;

import android.media.AudioAttributes;
import android.media.MediaMetadata;
import android.os.Handler;
import java.util.ArrayList;
import java.util.List;

/**
 * Stand-in shaped after the platform's MediaController, scripted by the glue test: what each read returns, which read
 * throws, how many reads were made, and the callbacks that the glue registered (the test calls them, as the platform
 * calls them from its handler).
 */
public final class MediaController {
    public static final class PlaybackInfo {
        public int type = 1;
        public AudioAttributes attributes;

        public int getPlaybackType() {
            return type;
        }

        public AudioAttributes getAudioAttributes() {
            return attributes;
        }
    }

    public abstract static class Callback {
        public void onPlaybackStateChanged(PlaybackState state) {}

        public void onMetadataChanged(MediaMetadata metadata) {}

        public void onAudioInfoChanged(PlaybackInfo info) {}

        public void onSessionDestroyed() {}
    }

    public static final class TransportControls {
        public final List<String> calls = new ArrayList<>();

        public void play() {
            calls.add("play");
        }

        public void pause() {
            calls.add("pause");
        }

        public void stop() {
            calls.add("stop");
        }

        public void seekTo(long position) {
            calls.add("seekTo " + position);
        }

        public void fastForward() {
            calls.add("fastForward");
        }

        public void rewind() {
            calls.add("rewind");
        }

        public void skipToNext() {
            calls.add("skipToNext");
        }

        public void skipToPrevious() {
            calls.add("skipToPrevious");
        }
    }

    public MediaSession.Token token = new MediaSession.Token();
    public String packageName;
    public PlaybackState state;
    /** When set, the state that read number n (from 1) returns, in place of {@link #state}: a session that ends. */
    public java.util.function.IntFunction<PlaybackState> stateScript;
    public MediaMetadata metadata;
    /** When set, each read of the metadata is a new one made by this, as every Binder read is. */
    public java.util.function.Supplier<MediaMetadata> metadataSource;
    public PlaybackInfo info;
    public final TransportControls controls = new TransportControls();
    public final List<Callback> callbacks = new ArrayList<>();
    /** What a read throws when set: the session has gone, or its data cannot be handed over. */
    public RuntimeException stateProblem;
    public RuntimeException metadataProblem;
    public RuntimeException infoProblem;
    public RuntimeException packageProblem;
    public int stateReads;
    public int metadataReads;

    public MediaController(String packageName) {
        this.packageName = packageName;
    }

    public MediaSession.Token getSessionToken() {
        return token;
    }

    public String getPackageName() {
        if (packageProblem != null) {
            throw packageProblem;
        }
        return packageName;
    }

    public PlaybackState getPlaybackState() {
        stateReads++;
        if (stateProblem != null) {
            throw stateProblem;
        }
        return stateScript != null ? stateScript.apply(stateReads) : state;
    }

    public MediaMetadata getMetadata() {
        metadataReads++;
        if (metadataProblem != null) {
            throw metadataProblem;
        }
        return metadataSource != null ? metadataSource.get() : metadata;
    }

    public PlaybackInfo getPlaybackInfo() {
        if (infoProblem != null) {
            throw infoProblem;
        }
        return info;
    }

    public TransportControls getTransportControls() {
        return controls;
    }

    public void registerCallback(Callback callback, Handler handler) {
        callbacks.add(callback);
    }

    public void unregisterCallback(Callback callback) {
        callbacks.remove(callback);
    }
}
