// SPDX-License-Identifier: GPL-2.0-or-later
package android.content;

/** Stand-in shaped after the platform's ContextWrapper. */
public class ContextWrapper extends Context {
    public ContextWrapper(Context base) {}

    @Override
    public String getPackageName() {
        return null;
    }

    @Override
    public Object getSystemService(String name) {
        return null;
    }
}
