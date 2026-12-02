// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

/**
 * What the platform calls when anything about the sessions may have changed. Any thread may call
 * it, and it costs a flag: the {@link Runner} reads the platform later, at its own pace, so a
 * burst of callbacks is one read.
 */
final class Wake {
    private volatile Runnable target;

    void attach(Runnable poke) {
        target = poke;
    }

    void poke() {
        Runnable poke = target;
        if (poke != null) {
            poke.run();
        }
    }
}
