// SPDX-License-Identifier: GPL-2.0-or-later
package android.os;

/** Stand-in shaped after the platform's HandlerThread. */
public class HandlerThread extends Thread {
    public HandlerThread(String name) {
        super(name);
    }

    public Looper getLooper() {
        return new Looper();
    }
}
