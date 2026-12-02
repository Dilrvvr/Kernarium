// SPDX-License-Identifier: GPL-2.0-or-later
package android.media;

/** Stand-in shaped after the platform's AudioAttributes. */
public final class AudioAttributes {
    public int usage;
    public int contentType;

    public int getUsage() {
        return usage;
    }

    public int getContentType() {
        return contentType;
    }
}
