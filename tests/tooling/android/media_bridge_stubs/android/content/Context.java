// SPDX-License-Identifier: GPL-2.0-or-later
package android.content;

/** Stand-in shaped after the platform's Context: what the media bridge's glue calls, and nothing it does not. */
public abstract class Context {
    public abstract String getPackageName();

    public String getOpPackageName() {
        return null;
    }

    public abstract Object getSystemService(String name);

    public final <T> T getSystemService(Class<T> type) {
        return null;
    }
}
