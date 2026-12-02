// SPDX-License-Identifier: GPL-2.0-or-later
package android.os;

/** Stand-in shaped after the platform's SystemClock; the glue test sets the two clocks. */
public class SystemClock {
    public static long uptime;
    public static long elapsed;

    public static long uptimeMillis() {
        return uptime;
    }

    public static long elapsedRealtime() {
        return elapsed;
    }
}
