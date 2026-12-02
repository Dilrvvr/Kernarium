// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.io.IOException;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;

/**
 * The tool's one loop: it waits for a poke, a command, the end of the host's stream or the time
 * the {@link Bridge} asked for, and then lets the bridge act. Only this thread calls the bridge
 * and so the platform; the callbacks of the platform and the thread that reads the host's frames
 * only leave a flag or a command, and never wait for the platform.
 */
final class Runner {
    /** The commands that wait for the loop; the reader waits when this many do, and so does the host. */
    static final int QUEUE_BOUND = 16;

    /** The tool's clock: milliseconds that never go back. */
    interface Clock {
        long millis();
    }

    private final Bridge bridge;
    private final Clock clock;
    private final Halt halt;
    private final Object lock = new Object();
    private boolean poked;
    private final ArrayDeque<Command> queue = new ArrayDeque<>();
    private int endStatus = -1;
    private boolean closing;

    Runner(Bridge bridge, Clock clock, Halt halt) {
        this.bridge = bridge;
        this.clock = clock;
        this.halt = halt;
    }

    /** Called from any thread when the platform's sessions may have changed. */
    void poke() {
        synchronized (lock) {
            poked = true;
            lock.notifyAll();
        }
    }

    /** Called by the thread that reads the host's frames; waits while {@link #QUEUE_BOUND} commands wait. */
    void submit(Command command) throws InterruptedException {
        synchronized (lock) {
            while (queue.size() >= QUEUE_BOUND && endStatus < 0) {
                lock.wait();
            }
            if (endStatus < 0) {
                queue.addLast(command);
                lock.notifyAll();
            }
        }
    }

    /** Called when the host's stream ends (status 0) or breaks the protocol (status 2). */
    void end(int status) {
        synchronized (lock) {
            if (endStatus < 0) {
                endStatus = status;
            }
            lock.notifyAll();
        }
    }

    /**
     * Runs until the host's stream ends or the platform fails; returns the exit status: the one
     * given to {@link #end}, or 1 for a failure of the platform or of the output. When the stream
     * is refused nothing more is written and no further command is carried out: every operation
     * looks at the {@link Halt} as it begins. When the host ends the stream in order (status 0)
     * the commands it had sent are carried out and answered first.
     */
    int run() {
        try {
            halt.check();
            long wake = bridge.step(clock.millis());
            while (true) {
                List<Command> batch;
                boolean wasPoked;
                synchronized (lock) {
                    long now = clock.millis();
                    while (!poked && queue.isEmpty() && endStatus < 0 && now < wake) {
                        long wait = wake == Bridge.NEVER ? 0 : wake - now;
                        lock.wait(wait);
                        now = clock.millis();
                    }
                    if (endStatus > 0) {
                        return endStatus;
                    }
                    closing = endStatus == 0;
                    wasPoked = poked;
                    poked = false;
                    batch = new ArrayList<>(queue);
                    queue.clear();
                    lock.notifyAll();
                }
                halt.check();
                if (wasPoked) {
                    bridge.poke();
                }
                for (Command command : batch) {
                    halt.check();
                    bridge.command(command, clock.millis());
                }
                if (closing) {
                    return Serve.EXIT_OK;
                }
                halt.check();
                wake = bridge.step(clock.millis());
            }
        } catch (Halt.Halted problem) {
            return Serve.EXIT_REFUSED;
        } catch (IOException | Bridge.FatalException problem) {
            // A host that ended its side of the stream in order may have closed the other: that is no failure.
            synchronized (lock) {
                return endStatus == Serve.EXIT_OK ? Serve.EXIT_OK : Serve.EXIT_FAILURE;
            }
        } catch (InterruptedException problem) {
            Thread.currentThread().interrupt();
            return Serve.EXIT_FAILURE;
        }
    }
}
