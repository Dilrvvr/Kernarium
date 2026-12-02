// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** A scripted platform, and a sink that keeps the frames. */
final class Fakes {
    private Fakes() {}

    static final String PACKAGE = "org.example.player";
    /** PLAY, PAUSE, SKIP_TO_PREVIOUS, SKIP_TO_NEXT, FAST_FORWARD, REWIND, STOP, SEEK_TO, PLAY_PAUSE. */
    static final long ALL_ACTIONS = 1 | 2 | 4 | 8 | 16 | 32 | 64 | 256 | 512;

    /** A clock the test sets, and the platform and the sink read: time passes only where the test says. */
    static final class Clock implements Runner.Clock {
        volatile long now;

        @Override
        public long millis() {
            return now;
        }

        /** Moves to {@code time} if that is later: time never goes back. */
        void reach(long time) {
            now = Math.max(now, time);
        }
    }

    /** What the platform says now; the test changes the fields between steps. */
    static final class Platform implements Bridge.Platform {
        volatile Snapshot current;
        volatile boolean failReads;
        /** While set, read() waits for it to be released: the tool's loop is busy in the platform. */
        volatile java.util.concurrent.CountDownLatch gate;
        volatile int reads;
        /** When set, the platform's own time: each read takes the next cost of {@link #readCosts}, a dispatch is noted. */
        Clock clock;
        /** How long each read takes, in order, then no time at all. */
        final java.util.ArrayDeque<Long> readCosts = new java.util.ArrayDeque<>();
        /** How long the loading of a picture takes, when there is a clock. */
        long artworkCost;
        /** The time of each dispatch. */
        final List<Long> dispatchTimes = new ArrayList<>();
        /** While set, dispatch() waits for it to be released: a call to a session that does not return. */
        volatile java.util.concurrent.CountDownLatch dispatchGate;
        /** How many calls to a session have begun (one that waits at the gate has begun). */
        volatile int dispatching;
        int artworkLoads;
        final Map<Object, PixelSource> pictures = new HashMap<>();
        Throwable artworkProblem;
        final List<String> dispatched = new ArrayList<>();
        int dispatchStatus = Protocol.STATUS_SENT;
        boolean dispatchThrows;
        /** What the session does as it is called, when it does anything: its state changes at once. */
        java.util.function.IntConsumer afterDispatch;

        @Override
        public Snapshot read() {
            java.util.concurrent.CountDownLatch wait = gate;
            if (wait != null) {
                try {
                    wait.await();
                } catch (InterruptedException problem) {
                    Thread.currentThread().interrupt();
                }
            }
            reads++;
            if (clock != null && !readCosts.isEmpty()) {
                clock.now += readCosts.removeFirst();
            }
            if (failReads) {
                throw new IllegalStateException("the media service is gone");
            }
            return current;
        }

        @Override
        public PixelSource loadArtwork(Object key) throws Exception {
            artworkLoads++;
            if (clock != null) {
                clock.now += artworkCost;
            }
            if (artworkProblem instanceof Exception) {
                throw (Exception) artworkProblem;
            }
            if (artworkProblem instanceof Error) {
                throw (Error) artworkProblem;
            }
            return pictures.get(key);
        }

        @Override
        public int dispatch(Snapshot session, int op, long argumentMs) {
            dispatching++;
            java.util.concurrent.CountDownLatch wait = dispatchGate;
            if (wait != null) {
                try {
                    wait.await();
                } catch (InterruptedException problem) {
                    Thread.currentThread().interrupt();
                }
            }
            if (dispatchThrows) {
                throw new IllegalStateException("the session is gone");
            }
            dispatched.add(op + ":" + argumentMs + ":" + session.packageName);
            if (afterDispatch != null) {
                afterDispatch.accept(op);
            }
            if (clock != null) {
                dispatchTimes.add(clock.now);
            }
            return dispatchStatus;
        }
    }

    /** The frames written, in order. */
    static final class Sink implements Bridge.Sink {
        final List<byte[]> frames = new ArrayList<>();
        /** When set, the time at which each frame was written. */
        Clock clock;
        final List<Long> times = new ArrayList<>();
        boolean fail;

        @Override
        public void write(byte[] frame) throws IOException {
            if (fail) {
                throw new IOException("broken pipe");
            }
            frames.add(frame);
            if (clock != null) {
                times.add(clock.now);
            }
        }

        int type(int index) {
            return frames.get(index)[2] & 0xFF;
        }

        List<Integer> types() {
            List<Integer> types = new ArrayList<>();
            for (int i = 0; i < frames.size(); i++) {
                types.add(type(i));
            }
            return types;
        }

        Map<String, String> decoded(int index) throws IOException {
            return FrameDecoder.decode(frames.get(index), 1);
        }

        void clear() {
            frames.clear();
            times.clear();
        }
    }

    static Snapshot snapshot(int state, long position, String title) {
        return new Snapshot(PACKAGE, state, position, state == 3 ? 1f : 0f, ALL_ACTIONS, 1, 2, 1, title, "Artist", "Album",
                200000, null, "handle");
    }

    static Snapshot withKey(Snapshot base, Object key) {
        return new Snapshot(base.packageName, base.state, base.positionMs, base.speed, base.actions, base.usage,
                base.contentType, base.playbackType, new String(base.title, java.nio.charset.StandardCharsets.UTF_8),
                new String(base.artist, java.nio.charset.StandardCharsets.UTF_8),
                new String(base.album, java.nio.charset.StandardCharsets.UTF_8), base.durationMs, key, base.handle);
    }

    static Snapshot withActions(Snapshot base, long actions) {
        return new Snapshot(base.packageName, base.state, base.positionMs, base.speed, actions, base.usage,
                base.contentType, base.playbackType, new String(base.title, java.nio.charset.StandardCharsets.UTF_8),
                "", "", base.durationMs, base.artworkKey, base.handle);
    }

    /** A picture of one colour. */
    static Picture solid(int width, int height, int argb) {
        return picture(width, height, (x, y) -> argb);
    }

    static Picture picture(int width, int height, java.util.function.IntBinaryOperator colour) {
        return new Picture(width, height, colour);
    }

    /** A picture that counts what is done to it: the rows read for a conversion, and the comparisons with another. */
    static final class Picture implements PixelSource {
        final int width;
        final int height;
        final java.util.function.IntBinaryOperator colour;
        int rows;
        int comparisons;
        /** Whether the platform cannot compare this picture: asked to, it throws. */
        boolean comparisonThrows;

        Picture(int width, int height, java.util.function.IntBinaryOperator colour) {
            this.width = width;
            this.height = height;
            this.colour = colour;
        }

        @Override
        public int width() {
            return width;
        }

        @Override
        public int height() {
            return height;
        }

        @Override
        public void readRow(int y, int[] row) {
            rows++;
            for (int x = 0; x < width; x++) {
                row[x] = colour.applyAsInt(x, y);
            }
        }

        @Override
        public boolean sameAs(PixelSource other) {
            comparisons++;
            if (comparisonThrows) {
                throw new IllegalStateException("the platform cannot compare the pictures");
            }
            if (!(other instanceof Picture) || other.width() != width || other.height() != height) {
                return false;
            }
            Picture picture = (Picture) other;
            for (int y = 0; y < height; y++) {
                for (int x = 0; x < width; x++) {
                    if (colour.applyAsInt(x, y) != picture.colour.applyAsInt(x, y)) {
                        return false;
                    }
                }
            }
            return true;
        }
    }
}
