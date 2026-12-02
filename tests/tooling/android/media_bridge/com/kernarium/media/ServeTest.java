// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.PrintStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.function.BooleanSupplier;

/** The whole tool but the platform, on real threads and streams: its lifetime, its exit statuses and its bounds. */
public final class ServeTest {
    private ServeTest() {}

    /** What the host writes: bytes that wait until the tool reads them; the end of the stream is a marker. */
    private static final class HostInput extends InputStream {
        private static final byte[] END = new byte[0];
        private final BlockingQueue<byte[]> chunks = new LinkedBlockingQueue<>();
        private byte[] current = new byte[0];
        private int at;

        void write(byte[] data) {
            chunks.add(data);
        }

        /** How many written chunks the tool has not taken yet. */
        int unread() {
            return chunks.size();
        }

        void close2() {
            chunks.add(END);
        }

        @Override
        public int read() throws IOException {
            byte[] one = new byte[1];
            return read(one, 0, 1) < 0 ? -1 : one[0] & 0xFF;
        }

        @Override
        public int read(byte[] into, int offset, int length) throws IOException {
            while (at >= current.length) {
                try {
                    current = chunks.take();
                } catch (InterruptedException problem) {
                    throw new IOException(problem);
                }
                at = 0;
                if (current == END) {
                    chunks.add(END);
                    return -1;
                }
            }
            int n = Math.min(length, current.length - at);
            System.arraycopy(current, at, into, offset, n);
            at += n;
            return n;
        }
    }

    /** What the tool writes. */
    private static final class HostOutput extends OutputStream {
        private final ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        volatile boolean broken;
        /** The writes that wait, by their number (the first write is 1): the host does not take that frame yet. */
        volatile java.util.Map<Integer, java.util.concurrent.CountDownLatch> holds = java.util.Map.of();
        private int writes;
        /** The number of the write that waits now, or 0. */
        volatile int heldAt;

        @Override
        public void write(int b) throws IOException {
            write(new byte[] {(byte) b}, 0, 1);
        }

        @Override
        public void write(byte[] data, int offset, int length) throws IOException {
            int number;
            synchronized (this) {
                number = ++writes;
            }
            java.util.concurrent.CountDownLatch wait = holds.get(number);
            if (wait != null) {
                heldAt = number;
                try {
                    wait.await();
                } catch (InterruptedException problem) {
                    throw new IOException(problem);
                }
                heldAt = 0;
            }
            synchronized (this) {
                if (broken) {
                    throw new IOException("broken pipe");
                }
                bytes.write(data, offset, length);
            }
        }

        synchronized List<byte[]> frames() {
            byte[] all = bytes.toByteArray();
            List<byte[]> frames = new ArrayList<>();
            int at = 0;
            while (at < all.length) {
                long length = ByteBuffer.wrap(all, at + 4, 4).order(ByteOrder.LITTLE_ENDIAN).getInt() & 0xFFFFFFFFL;
                frames.add(java.util.Arrays.copyOfRange(all, at, at + 8 + (int) length));
                at += 8 + (int) length;
            }
            return frames;
        }

        synchronized int size() {
            return bytes.size();
        }
    }

    /** The tool, running on a thread. */
    private static final class Running {
        final HostInput in = new HostInput();
        final HostOutput out = new HostOutput();
        final ByteArrayOutputStream errBytes = new ByteArrayOutputStream();
        final PrintStream err = new PrintStream(errBytes, true);
        final Fakes.Platform platform = new Fakes.Platform();
        volatile Wake wake;
        volatile int status = -1;
        final Thread thread;

        Running(String[] args, boolean platformFails) {
            this(args, platformFails, java.util.Map.of());
        }

        /** With {@code initial}, the platform holds that state before the tool starts: its first read, however soon, sees it. */
        Running(String[] args, boolean platformFails, Snapshot initial) {
            this(args, platformFails, java.util.Map.of(), initial);
        }

        /** With {@code hold}, the first write waits for it: the tool is busy writing HELLO. */
        Running(String[] args, boolean platformFails, java.util.concurrent.CountDownLatch hold) {
            this(args, platformFails, java.util.Map.of(1, hold));
        }

        /** With {@code holds}, the writes that they number wait for their latch. */
        Running(String[] args, boolean platformFails, java.util.Map<Integer, java.util.concurrent.CountDownLatch> holds) {
            this(args, platformFails, holds, null);
        }

        private Running(String[] args, boolean platformFails, java.util.Map<Integer, java.util.concurrent.CountDownLatch> holds, Snapshot initial) {
            out.holds = holds;
            platform.current = initial;
            thread = new Thread(() -> status = Serve.run(args, in, out, err, w -> {
                wake = w;
                if (platformFails) {
                    throw new IllegalStateException("no media service");
                }
                return platform;
            }, () -> System.nanoTime() / 1_000_000), "tool");
            thread.setDaemon(true);
            thread.start();
        }

        int await() throws InterruptedException {
            thread.join(10_000);
            Check.isTrue(!thread.isAlive(), "the tool ended");
            return status;
        }

        String errText() {
            return new String(errBytes.toByteArray(), StandardCharsets.UTF_8);
        }
    }

    private static void waitFor(BooleanSupplier condition, String what) throws InterruptedException {
        for (int i = 0; i < 500; i++) {
            if (condition.getAsBoolean()) {
                return;
            }
            Thread.sleep(10);
        }
        throw new AssertionError("timed out waiting for " + what);
    }

    private static byte[] command(long id, int op, long argument, String packageName) {
        byte[] name = packageName.getBytes(StandardCharsets.UTF_8);
        ByteBuffer buffer = ByteBuffer.allocate(8 + 15 + name.length).order(ByteOrder.LITTLE_ENDIAN);
        buffer.put((byte) 'K').put((byte) 'M').put((byte) Protocol.COMMAND).put((byte) 0).putInt(15 + name.length);
        buffer.putInt((int) id).put((byte) op).putLong(argument).putShort((short) name.length).put(name);
        return buffer.array();
    }

    public static void main(String[] args) throws Exception {
        usage();
        lifetime();
        wakeAndCommands();
        refusals();
        refusalWhileWriting();
        refusalDuringCommands();
        commandsBeforeTheEnd();
        floods();
        backpressure();
        Check.pass("ServeTest");
    }

    private static void usage() throws Exception {
        for (String[] bad : new String[][] {{}, {"serve"}, {"serve", "1", "2"}, {"serve", "x"}, {"serve", "0"}, {"serve", "10"},
                {"serve", ""}, {"list"}, {"serve", "-1"}, {"SERVE", "1"}}) {
            Running run = new Running(bad, false);
            Check.equal(Serve.EXIT_USAGE, run.await(), "a usage error: " + String.join(" ", bad));
            Check.equal(0, run.out.size(), "and nothing on the output");
            Check.isTrue(run.errText().contains("kernarium_media"), "and the tool's own words on standard error");
        }
        Running other = new Running(new String[] {"serve", "2"}, false);
        Check.equal(Serve.EXIT_REFUSED, other.await(), "a version the tool does not speak is refused");
        Check.equal(0, other.out.size(), "with no HELLO");
        Running dead = new Running(new String[] {"serve", "1"}, true);
        Check.equal(Serve.EXIT_FAILURE, dead.await(), "a platform that cannot start is a failure");
        Check.equal(0, dead.out.size(), "with no HELLO");
        Check.isTrue(dead.errText().contains("no media service"), "that says why");
    }

    /** It starts with HELLO and the whole state, and ends when the host's side of the stream does. */
    private static void lifetime() throws Exception {
        Running run = new Running(new String[] {"serve", "1"}, false, Fakes.snapshot(3, 5000, "Song"));
        waitFor(() -> run.out.frames().size() >= 2, "HELLO and the first NOW");
        List<byte[]> frames = run.out.frames();
        Check.equal("1", FrameDecoder.decode(frames.get(0), 1).get("version"), "HELLO names version 1");
        Check.equal("Song", new String(Check.fromHex(FrameDecoder.decode(frames.get(1), 1).get("title")), StandardCharsets.UTF_8),
                "the first NOW carries the whole state");
        Check.isTrue(run.thread.isAlive(), "the tool runs while the stream does");
        run.in.close2();
        Check.equal(Serve.EXIT_OK, run.await(), "the end of the host's stream is the tool's end, with status 0");
        Check.equal(2, run.out.frames().size(), "and nothing was written after");

        // A host that goes away while the tool writes: the write fails, the tool ends.
        Running broken = new Running(new String[] {"serve", "1"}, false);
        broken.out.broken = true;
        broken.platform.current = Fakes.snapshot(3, 5000, "Song");
        Check.equal(Serve.EXIT_FAILURE, broken.await(), "a broken output is a failure");
        broken.in.close2();

        // A platform that keeps failing ends the tool.
        Running failing = new Running(new String[] {"serve", "1"}, false);
        failing.platform.failReads = true;
        Check.equal(Serve.EXIT_FAILURE, failing.await(), "a platform that keeps failing ends the tool with status 1");
        Check.equal(1, failing.out.frames().size(), "after HELLO");
    }

    /** A callback of the platform reaches the host; a command reaches the session and is answered. */
    private static void wakeAndCommands() throws Exception {
        Running run = new Running(new String[] {"serve", "1"}, false, Fakes.snapshot(2, 5000, "One"));
        waitFor(() -> run.out.frames().size() >= 2, "the first NOW");
        run.platform.current = Fakes.snapshot(2, 5000, "Two");
        run.wake.poke();
        waitFor(() -> run.out.frames().size() >= 3, "the NOW after a poke");
        Check.equal("Two", new String(Check.fromHex(FrameDecoder.decode(run.out.frames().get(2), 1).get("title")),
                StandardCharsets.UTF_8), "that carries the new state");
        run.in.write(command(41, Protocol.OP_NEXT, 0, Fakes.PACKAGE));
        waitFor(() -> run.out.frames().size() >= 4, "the RESULT");
        Check.equal("41", FrameDecoder.decode(run.out.frames().get(3), 1).get("id"), "the RESULT names the command");
        Check.equal("0", FrameDecoder.decode(run.out.frames().get(3), 1).get("status"), "as sent");
        Check.equal("[4:0:" + Fakes.PACKAGE + "]", run.platform.dispatched.toString(), "and it reached the session");
        // A frame of an unknown type is skipped; a command split across writes is read whole.
        run.in.write(new byte[] {'K', 'M', 0x7e, 0, 3, 0, 0, 0, 'a', 'b', 'c'});
        byte[] split = command(42, Protocol.OP_PAUSE, 0, Fakes.PACKAGE);
        run.in.write(java.util.Arrays.copyOfRange(split, 0, 3));
        run.in.write(java.util.Arrays.copyOfRange(split, 3, 13));
        run.in.write(java.util.Arrays.copyOfRange(split, 13, split.length));
        waitFor(() -> run.out.frames().size() >= 5, "the second RESULT");
        Check.equal("42", FrameDecoder.decode(run.out.frames().get(4), 1).get("id"), "the command after the skipped frame");
        run.in.close2();
        Check.equal(Serve.EXIT_OK, run.await(), "the end");
    }

    /** Bytes that break the protocol end the stream at once with status 2 and one line of explanation. */
    private static void refusals() throws Exception {
        byte[][] bad = {
            new byte[] {'K', 'X', 1, 0, 0, 0, 0, 0},
            new byte[] {'K', 'M', (byte) Protocol.COMMAND, 1, 0, 0, 0, 0},
            new byte[] {'K', 'M', (byte) Protocol.COMMAND, 0, 1, 0x40, 0, 0},
            new byte[] {'K', 'M', 0x7e, 0, 1, 0x40, 0, 0},
            new byte[] {'K', 'M', 0x7e, 0, (byte) 0xff, (byte) 0xff, (byte) 0xff, (byte) 0xff},
            new byte[] {'K', 'M', (byte) Protocol.COMMAND, 0, 3, 0, 0, 0, 1, 2, 3},
            new byte[] {'K', 'M', (byte) Protocol.COMMAND},
        };
        for (int i = 0; i < bad.length; i++) {
            Running run = new Running(new String[] {"serve", "1"}, false, Fakes.snapshot(2, 5000, "One"));
            waitFor(() -> run.out.frames().size() >= 2, "the first NOW");
            run.in.write(bad[i]);
            if (i == bad.length - 1) {
                run.in.close2();
            }
            Check.equal(Serve.EXIT_REFUSED, run.await(), "bad bytes " + i + " end the stream with status 2");
            Check.equal(2, run.out.frames().size(), "and nothing is written after them");
            Check.isTrue(!run.errText().isEmpty() && run.errText().indexOf('\n') == run.errText().length() - 1,
                    "and say why in one line: " + run.errText());
        }
    }

    /** Bytes that break the protocol, found while the tool writes: the frame begun is whole, and nothing begins after it. */
    private static void refusalWhileWriting() throws Exception {
        java.util.concurrent.CountDownLatch hold = new java.util.concurrent.CountDownLatch(1);
        Running run = new Running(new String[] {"serve", "1"}, false, hold);
        run.platform.current = Fakes.snapshot(2, 5000, "One");
        waitFor(() -> run.out.heldAt == 1, "HELLO in flight");
        run.in.write(new byte[] {'K', 'X', 1, 0, 0, 0, 0, 0});
        waitFor(() -> !run.errText().isEmpty(), "the refusal");
        hold.countDown();
        Check.equal(Serve.EXIT_REFUSED, run.await(), "the refusal ends the stream with status 2");
        Check.equal(1, run.out.frames().size(), "and of the frames only the HELLO that was begun was written");
    }

    /** The same while the tool carries out a batch of commands: the answer begun is whole, and no other command is carried out. */
    private static void refusalDuringCommands() throws Exception {
        java.util.concurrent.CountDownLatch inNow = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch inResult = new java.util.concurrent.CountDownLatch(1);
        Running run = new Running(new String[] {"serve", "1"}, false, java.util.Map.of(2, inNow, 3, inResult));
        run.platform.current = Fakes.snapshot(2, 5000, "One");
        waitFor(() -> run.out.heldAt == 2, "the first NOW in flight");
        for (int i = 0; i < 3; i++) {
            run.in.write(command(i, Protocol.OP_NEXT, 0, Fakes.PACKAGE));
        }
        Thread.sleep(300);
        inNow.countDown();
        waitFor(() -> run.out.heldAt == 3, "the first answer in flight");
        run.in.write(new byte[] {'K', 'X', 1, 0, 0, 0, 0, 0});
        waitFor(() -> !run.errText().isEmpty(), "the refusal");
        inResult.countDown();
        Check.equal(Serve.EXIT_REFUSED, run.await(), "the refusal ends the stream with status 2");
        Check.equal(1, run.platform.dispatched.size(), "of the three commands only the one begun reached the session");
        Check.equal(3, run.out.frames().size(), "and of the frames after the NOW only its answer was written");
    }

    /** The host that ends its stream in order has its commands carried out and answered first. */
    private static void commandsBeforeTheEnd() throws Exception {
        java.util.concurrent.CountDownLatch hold = new java.util.concurrent.CountDownLatch(1);
        Running run = new Running(new String[] {"serve", "1"}, false, hold);
        run.platform.current = Fakes.snapshot(2, 5000, "One");
        waitFor(() -> run.out.heldAt == 1, "HELLO in flight");
        run.in.write(command(7, Protocol.OP_NEXT, 0, Fakes.PACKAGE));
        run.in.write(command(8, Protocol.OP_PREVIOUS, 0, Fakes.PACKAGE));
        run.in.close2();
        Thread.sleep(300);
        hold.countDown();
        Check.equal(Serve.EXIT_OK, run.await(), "the end of the stream is status 0");
        Check.equal("[4:0:" + Fakes.PACKAGE + ", 5:0:" + Fakes.PACKAGE + "]", run.platform.dispatched.toString(),
                "the two commands that were sent reached the session");
        List<String> answered = new ArrayList<>();
        for (byte[] frame : run.out.frames()) {
            if ((frame[2] & 0xFF) == Protocol.RESULT) {
                answered.add(FrameDecoder.decode(frame, 1).get("id"));
            }
        }
        Check.equal(java.util.Arrays.asList("7", "8"), answered, "and each was answered");
        // The host that closed both its sides does not make the end a failure: the answers have nowhere to go.
        java.util.concurrent.CountDownLatch holdAgain = new java.util.concurrent.CountDownLatch(1);
        Running closed = new Running(new String[] {"serve", "1"}, false, holdAgain);
        closed.platform.current = Fakes.snapshot(2, 5000, "One");
        waitFor(() -> closed.out.heldAt == 1, "HELLO in flight");
        closed.in.write(command(9, Protocol.OP_NEXT, 0, Fakes.PACKAGE));
        closed.in.close2();
        Thread.sleep(300);
        closed.out.broken = true;
        holdAgain.countDown();
        Check.equal(Serve.EXIT_OK, closed.await(), "a host that is gone at the end is no failure");
    }

    /** A host that floods the tool is held by the bounded queue and the command rate. */
    private static void floods() throws Exception {
        Running run = new Running(new String[] {"serve", "1"}, false, Fakes.snapshot(2, 5000, "One"));
        waitFor(() -> run.out.frames().size() >= 2, "the first NOW");
        int count = 300;
        for (int i = 0; i < count; i++) {
            run.in.write(command(i, Protocol.OP_NEXT, 0, Fakes.PACKAGE));
        }
        waitFor(() -> {
            int results = 0;
            for (byte[] frame : run.out.frames()) {
                results += (frame[2] & 0xFF) == Protocol.RESULT ? 1 : 0;
            }
            return results >= count;
        }, "an answer to every command");
        Check.isTrue(run.platform.dispatched.size() <= 8 * 4, "no more than 8 a second reached the session: " + run.platform.dispatched.size());
        Check.isTrue(run.platform.dispatched.size() >= 8, "and the first ones did");
        run.in.close2();
        Check.equal(Serve.EXIT_OK, run.await(), "the end");
    }

    /** While the loop is busy in a call to a session, the tool takes only a few commands from the host's stream and leaves the rest unread. */
    private static void backpressure() throws Exception {
        Running run = new Running(new String[] {"serve", "1"}, false, Fakes.snapshot(2, 5000, "One"));
        waitFor(() -> run.out.frames().size() >= 2, "the first NOW");
        java.util.concurrent.CountDownLatch gate = new java.util.concurrent.CountDownLatch(1);
        run.platform.dispatchGate = gate;
        int count = 200;
        for (int i = 0; i < count; i++) {
            run.in.write(command(i, Protocol.OP_NEXT, 0, Fakes.PACKAGE));
        }
        Thread.sleep(500);
        int unread = run.in.unread();
        // The loop holds the batch it took (at most QUEUE_BOUND) and the reader fills the queue again behind it.
        Check.isTrue(unread >= count - (2 * 16 + 3), "the tool left the stream alone while it held 32 commands: " + unread + " of " + count + " unread");
        gate.countDown();
        run.platform.dispatchGate = null;
        waitFor(() -> {
            int results = 0;
            for (byte[] frame : run.out.frames()) {
                results += (frame[2] & 0xFF) == Protocol.RESULT ? 1 : 0;
            }
            return results >= count;
        }, "an answer to every command");
        run.in.close2();
        Check.equal(Serve.EXIT_OK, run.await(), "the end");
    }
}
