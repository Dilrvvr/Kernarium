// SPDX-License-Identifier: GPL-2.0-or-later
package android.os;

/** Stand-in shaped after the platform's Handler: a posted job runs at once, on the caller's thread. */
public class Handler {
    public Handler(Looper looper) {}

    public boolean post(Runnable job) {
        job.run();
        return true;
    }
}
