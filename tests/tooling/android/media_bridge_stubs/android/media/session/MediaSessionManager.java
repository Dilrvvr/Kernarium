// SPDX-License-Identifier: GPL-2.0-or-later
package android.media.session;

import android.content.ComponentName;
import android.content.Context;
import android.os.Handler;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.Executor;

/**
 * Stand-in shaped after the platform's MediaSessionManager, scripted through its static fields: the sessions it lists,
 * the media key session, a failure of the listing, and the two listeners that the glue registered.
 */
public final class MediaSessionManager {
    public interface OnActiveSessionsChangedListener {
        void onActiveSessionsChanged(List<MediaController> controllers);
    }

    public interface OnMediaKeyEventSessionChangedListener {
        void onMediaKeyEventSessionChanged(String packageName, MediaSession.Token sessionToken);
    }

    public static List<MediaController> sessions = new ArrayList<>();
    public static MediaSession.Token mediaKey;
    public static RuntimeException listProblem;
    public static OnActiveSessionsChangedListener activeListener;
    public static OnMediaKeyEventSessionChangedListener keyListener;

    /** Forgets everything a test set. */
    public static void reset() {
        sessions = new ArrayList<>();
        mediaKey = null;
        listProblem = null;
        activeListener = null;
        keyListener = null;
    }

    public MediaSessionManager(Context context) {}

    public List<MediaController> getActiveSessions(ComponentName notificationListener) {
        if (listProblem != null) {
            throw listProblem;
        }
        return new ArrayList<>(sessions);
    }

    public MediaSession.Token getMediaKeyEventSession() {
        return mediaKey;
    }

    public void addOnActiveSessionsChangedListener(OnActiveSessionsChangedListener listener, ComponentName component,
            Handler handler) {
        activeListener = listener;
    }

    public void addOnMediaKeyEventSessionChangedListener(Executor executor,
            OnMediaKeyEventSessionChangedListener listener) {
        keyListener = listener;
    }
}
