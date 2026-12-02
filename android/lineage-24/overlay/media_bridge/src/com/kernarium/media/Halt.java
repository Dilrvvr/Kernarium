// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.io.IOException;

/**
 * Whether the host's stream was refused: once the tool has found bytes that the protocol does not
 * allow it writes nothing more and carries out no further command, and the one thing that knows is
 * here. The thread that reads the host's frames records the refusal; every operation of the loop
 * looks at the record when it starts (a frame being written, a command being carried out), so an
 * operation that began before the record is whole, and none begins after it.
 */
final class Halt {
    /** Thrown by a write or a command that was about to begin after the refusal. */
    static final class Halted extends IOException {
        private static final long serialVersionUID = 1L;

        Halted() {
            super("the host's stream was refused");
        }
    }

    private volatile boolean refused;

    /** Records the refusal; from now on every operation that begins ends with {@link Halted}. */
    void refuse() {
        refused = true;
    }

    boolean refused() {
        return refused;
    }

    /** Throws {@link Halted} if the stream was refused. */
    void check() throws Halted {
        if (refused) {
            throw new Halted();
        }
    }

    /** A sink that writes nothing once the stream was refused. */
    Bridge.Sink guard(Bridge.Sink sink) {
        return frame -> {
            check();
            sink.write(frame);
        };
    }
}
