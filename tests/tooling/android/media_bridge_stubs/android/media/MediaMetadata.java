// SPDX-License-Identifier: GPL-2.0-or-later
package android.media;

import android.graphics.Bitmap;
import java.util.HashMap;
import java.util.Map;

/** Stand-in shaped after the platform's MediaMetadata, scripted: values by key, and a key whose read throws. */
public final class MediaMetadata {
    public static final String METADATA_KEY_TITLE = "android.media.metadata.TITLE";
    public static final String METADATA_KEY_DISPLAY_TITLE = "android.media.metadata.DISPLAY_TITLE";
    public static final String METADATA_KEY_ARTIST = "android.media.metadata.ARTIST";
    public static final String METADATA_KEY_ALBUM_ARTIST = "android.media.metadata.ALBUM_ARTIST";
    public static final String METADATA_KEY_DISPLAY_SUBTITLE = "android.media.metadata.DISPLAY_SUBTITLE";
    public static final String METADATA_KEY_ALBUM = "android.media.metadata.ALBUM";
    public static final String METADATA_KEY_DURATION = "android.media.metadata.DURATION";
    public static final String METADATA_KEY_ALBUM_ART = "android.media.metadata.ALBUM_ART";
    public static final String METADATA_KEY_ART = "android.media.metadata.ART";
    public static final String METADATA_KEY_DISPLAY_ICON = "android.media.metadata.DISPLAY_ICON";

    public final Map<String, Object> values = new HashMap<>();
    /** A key whose value the platform cannot hand over: reading it throws. */
    public final Map<String, RuntimeException> problems = new HashMap<>();

    private void check(String key) {
        RuntimeException problem = problems.get(key);
        if (problem != null) {
            throw problem;
        }
    }

    public String getString(String key) {
        check(key);
        Object value = values.get(key);
        return value instanceof CharSequence ? value.toString() : null;
    }

    public long getLong(String key) {
        check(key);
        Object value = values.get(key);
        return value instanceof Long ? (Long) value : 0;
    }

    public Bitmap getBitmap(String key) {
        check(key);
        Object value = values.get(key);
        return value instanceof Bitmap ? (Bitmap) value : null;
    }
}
