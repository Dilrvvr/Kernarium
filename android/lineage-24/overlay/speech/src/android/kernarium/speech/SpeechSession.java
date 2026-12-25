// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.List;
import java.util.Locale;
import java.util.TreeMap;
import java.util.function.BooleanSupplier;
import java.util.function.Supplier;

import static android.kernarium.speech.SpeechWire.Kind;

/** One connection. The socket thread calls receive, tick and the writer methods. */
final class SpeechSession {
    static final int DELIVERY_GAP_MILLIS = 10; // Rounded up from the image proof's relay measurement.
    static final int FRAME_MILLIS = 2000;
    private static final int ACK_MILLIS = 200;
    private static final int PROGRESS_MILLIS = 250;
    private static final int[] FIRST_MILLIS = {150, 600, 303, 600};
    private static final long MAX_ID = 0xffffffffL;
    // Answer records retain only bounded validation state after their output is discarded.
    private static final int ANSWER_MEMORY = 128 * 1024;

    enum End { COMPLETE, TRUNCATED, FAILED, REFUSED, TIMEOUT, LOSS, STOPPED }

    static final class Counts {
        private long sessions, chunks, creditStalls, longestGap, pausedMillis;
        private final long[] refusals = new long[5];
        private final long[] timeouts = new long[6];
        private final long[] outcomes = new long[End.values().length];
        private final TreeMap<String, Long> closes = new TreeMap<>();

        synchronized void paired() { ++sessions; }
        synchronized void sent() { ++chunks; }
        synchronized void stalled() { ++creditStalls; }
        synchronized void gap(long millis) { longestGap = Math.max(longestGap, millis); }
        synchronized void pause(long millis) { pausedMillis += millis; }
        synchronized void refused(int reason) { ++refusals[reason - 1]; }
        synchronized void timedOut(int category) { ++timeouts[category]; }
        synchronized void end(End result) { ++outcomes[result.ordinal()]; }
        synchronized void closed(String reason) { closes.merge(reason, 1L, Long::sum); }

        synchronized void dump(PrintWriter out) {
            out.printf(Locale.ROOT, "hostSessions=%d hostChunks=%d hostCreditStalls=%d hostLongestGapMillis=%d "
                    + "hostPausedMillis=%d hostDeliveryGapMillis=%d%n",
                    sessions, chunks, creditStalls, longestGap, pausedMillis, DELIVERY_GAP_MILLIS);
            for (End result : End.values()) {
                out.printf(Locale.ROOT, "hostEnd_%s=%d%n", result.name(), outcomes[result.ordinal()]);
            }
            for (int index = 0; index < refusals.length; index++) {
                out.printf(Locale.ROOT, "hostRefusal%d=%d%n", index + 1, refusals[index]);
            }
            for (int index = 0; index < timeouts.length; index++) {
                out.printf(Locale.ROOT, "hostTimeout%d=%d%n", index, timeouts[index]);
            }
            long errors = 0;
            for (var close : closes.entrySet()) {
                out.printf(Locale.ROOT, "hostClose_%s=%d%n", close.getKey(), close.getValue());
                if (!close.getKey().equals("io") && !close.getKey().equals("shutdown")
                        && !close.getKey().equals("ack_wait") && !close.getKey().equals("id_exhausted")) {
                    errors += close.getValue();
                }
            }
            out.printf(Locale.ROOT, "hostProtocolErrors=%d%n", errors);
        }
    }

    static final class Chunk {
        final long request;
        final long number;
        private final int textUnits;
        private final BitSet splitPairs;
        private final byte[] rangeCounts;
        final TreeMap<Integer, SpeechWire.Range> markers = new TreeMap<>();
        private BitSet forwarded = new BitSet();
        ArrayDeque<byte[]> pcm = new ArrayDeque<>();
        private final Object owner;
        private long deadline = Long.MAX_VALUE;
        private long pausedAt = -1;
        private long lastFrameAt = -1;
        private int startClass;
        private long receivedSamples;
        private long acceptedSamples;
        private boolean submitted;
        private boolean acknowledged;
        private boolean heardPcm;
        private boolean stopped;
        private End end;

        Chunk(Object owner, long request, long number, String text) {
            this.owner = owner;
            this.request = request;
            this.number = number;
            textUnits = text.length();
            rangeCounts = new byte[(textUnits + 3) / 4];
            splitPairs = new BitSet(textUnits);
            for (int index = 1; index < text.length(); index++) {
                if (Character.isSurrogatePair(text.charAt(index - 1), text.charAt(index))) {
                    splitPairs.set(index);
                }
            }
        }
        int answerMemory() {
            // Include the record, buffers' headers and the worst-case scalar-boundary bitmap.
            return 256 + rangeCounts.length + (textUnits + 7) / 8;
        }
    }

    record Output(byte[] pcm, List<SpeechWire.Range> ranges) {}
    record Result(End end, int resume) {}

    static final class Write {
        final SpeechWire.Frame frame;
        final ByteBuffer bytes;
        final Chunk chunk;
        final boolean replaceable;

        Write(SpeechWire.Frame frame, Chunk chunk, boolean replaceable) {
            this.frame = frame;
            this.bytes = ByteBuffer.wrap(SpeechWire.encode(frame));
            this.chunk = chunk;
            this.replaceable = replaceable;
        }
    }

    private final SpeechEngine.Clock clock;
    private final Runnable signal;
    private final BooleanSupplier touchExploration;
    private final Supplier<Locale> systemLocale;
    private final Counts counts;
    private final int deliveryGap;
    private final ArrayDeque<Write> pending = new ArrayDeque<>();
    private final ArrayDeque<Chunk> answers = new ArrayDeque<>();
    private int answerMemory;
    private Write writing;
    private Chunk open;
    private Chunk outputChunk;
    private Object lastOwner;
    private long lastRequest;
    private long lastChunk;
    private long generation;
    private long received;
    private long taken;
    private long credited;
    private long offeredCredit;
    private long buffered;
    private long compared = -1;
    private boolean foreign;
    private boolean available;
    private boolean closed;
    private Boolean lastReader;
    private List<Locale> voices = List.of();

    SpeechSession(SpeechEngine.Clock clock, Runnable signal, BooleanSupplier touchExploration,
            Supplier<Locale> systemLocale, Counts counts, int deliveryGap) {
        this.clock = clock;
        this.signal = signal;
        this.touchExploration = touchExploration;
        this.systemLocale = systemLocale;
        this.counts = counts;
        this.deliveryGap = deliveryGap;
        pending.add(new Write(frame(Kind.HELLO_G, 0, 0, new SpeechWire.HelloGuest(1, 0, SpeechWire.WINDOW)),
                null, false));
    }

    synchronized boolean closed() { return closed; }

    synchronized boolean paired() { return generation != 0 && !closed; }

    synchronized List<Locale> voices() { return voices; }

    synchronized boolean serves(Locale locale) {
        return available && SpeechLanguages.availableFromHost(locale, voices);
    }

    synchronized Chunk submit(Object owner, Locale locale, String text, int rate, int pitch) {
        if (!serves(locale) || outputChunk != null || !SpeechText.canRouteToHost(text)) {
            return null;
        }
        String tag = SpeechWire.languageTag(locale);
        if (tag == null) {
            return null;
        }
        var body = new SpeechWire.Speak(Math.min(SpeechWire.MAX_RATE, Math.max(SpeechWire.MIN_RATE, rate)),
                Math.min(SpeechWire.MAX_PITCH, Math.max(SpeechWire.MIN_PITCH, pitch)),
                tag.getBytes(StandardCharsets.US_ASCII), text.getBytes(StandardCharsets.UTF_8));
        if (!SpeechWire.validSpeak(body)) {
            return null;
        }
        long request = lastOwner == owner ? lastRequest : lastRequest + 1;
        long number = lastOwner == owner ? lastChunk + 1 : 1;
        if (request > MAX_ID || number > MAX_ID) {
            close("id_exhausted");
            return null;
        }
        var chunk = new Chunk(owner, request, number, text);
        if (answerMemory + chunk.answerMemory() > ANSWER_MEMORY) {
            return null;
        }
        open = chunk;
        outputChunk = open;
        enqueue(frame(Kind.SPEAK, request, number, body), open, false);
        return open;
    }

    synchronized void touchChanged() {
        if (generation != 0 && !closed && !foreign) {
            reader(true);
        }
    }

    synchronized void prewarm(Locale locale) {
        String tag = SpeechWire.languageTag(locale);
        if (!closed && !foreign && tag != null && SpeechLanguages.availableFromHost(locale, voices)) {
            enqueue(frame(Kind.PREWARM, 0, 0, new SpeechWire.Tags(List.of(tag))), null, true);
        }
    }

    private void reader(boolean replaceable) {
        boolean enabled = touchExploration.getAsBoolean();
        if (lastReader == null || lastReader != enabled) {
            lastReader = enabled;
            enqueue(frame(Kind.READER, 0, 0, new SpeechWire.Reader(enabled ? 1 : 0)), null, replaceable);
        }
    }

    private SpeechWire.Frame frame(Kind kind, long request, long chunk, SpeechWire.Body body) {
        return new SpeechWire.Frame(new SpeechWire.Header(kind, generation, request, chunk), body);
    }

    private void enqueue(SpeechWire.Frame frame, Chunk chunk, boolean replaceable) {
        if (replaceable) {
            var kind = frame.header().kind();
            pending.removeIf(write -> write.replaceable && write.frame.header().kind() == kind);
        }
        pending.addLast(new Write(frame, chunk, replaceable));
        signal.run();
    }

    synchronized Write nextWrite() {
        while (!closed) {
            if (writing == null) {
                writing = pending.pollFirst();
            }
            if (writing == null || writing.frame.header().kind() != Kind.SPEAK || writing.bytes.position() != 0
                    || (available && !writing.chunk.stopped)) {
                break;
            }
            Chunk chunk = writing.chunk;
            writing = null;
            pending.removeIf(write -> write.chunk == chunk);
            if (open == chunk) {
                open = null;
            }
            end(chunk, End.REFUSED);
            notifyAll();
        }
        return writing;
    }

    synchronized boolean wantsWrite() { return !closed && (writing != null || !pending.isEmpty()); }

    synchronized void written(Write write) {
        if (closed || writing != write) {
            return;
        }
        writing = null;
        long now = compareTime();
        if (write.frame.header().kind() == Kind.SPEAK) {
            Chunk chunk = write.chunk;
            lastOwner = chunk.owner;
            lastRequest = chunk.request;
            lastChunk = chunk.number;
            chunk.submitted = true;
            answers.addLast(chunk);
            answerMemory += chunk.answerMemory();
            if (!chunk.stopped) {
                chunk.deadline = now + ACK_MILLIS + deliveryGap;
            }
            counts.sent();
        } else if (write.frame.body() instanceof SpeechWire.Credit credit) {
            credited = credit.bytes();
            if (open != null && open.pausedAt >= 0 && received - credited < SpeechWire.WINDOW) {
                open.deadline += now - open.pausedAt;
                open.pausedAt = -1;
                open.lastFrameAt = now;
            }
        }
        notifyAll();
    }

    synchronized void receive(ByteBuffer frame) {
        if (closed || foreign) {
            return;
        }
        try {
            long now = compareTime();
            expire(now);
            if (closed) {
                return;
            }
            var header = SpeechWire.readHeader(frame, true);
            if (generation == 0) {
                require(header.kind() == Kind.HELLO_H, "before_hello");
                var hello = SpeechWire.decodeBody(header, frame);
                if (hello.body() instanceof SpeechWire.ForeignHello) {
                    foreign = true;
                    return;
                }
                generation = header.generation();
                counts.paired();
                reader(false);
                String tag = SpeechWire.languageTag(systemLocale.get());
                List<String> tags = tag == null || tag.equalsIgnoreCase("en-US")
                        ? List.of("en-US") : List.of(tag, "en-US");
                enqueue(frame(Kind.PREWARM, 0, 0, new SpeechWire.Tags(tags)), null, false);
                return;
            }
            require(header.generation() == generation, "generation");
            if (header.kind() == null) {
                return;
            }
            require(header.kind() != Kind.HELLO_H, "second_hello");
            var body = SpeechWire.decodeBody(header, frame).body();
            switch (header.kind()) {
                case VOICES -> voices = ((SpeechWire.Tags) body).values().stream().map(Locale::forLanguageTag).toList();
                case AVAIL -> available = ((SpeechWire.Availability) body).state() == 1;
                case ACK, PCM, RANGE, DONE -> answer(header, body, now);
                default -> throw new SpeechWire.InvalidFrame("direction");
            }
        } catch (SpeechWire.InvalidFrame invalid) {
            close(invalid.getMessage());
        }
    }

    private void answer(SpeechWire.Header header, SpeechWire.Body body, long now) throws SpeechWire.InvalidFrame {
        Chunk chunk = answers.peekFirst();
        require(chunk != null && chunk.request == header.request() && chunk.number == header.chunk(), "id");
        if (body instanceof SpeechWire.Ack ack) {
            require(!chunk.acknowledged, "ack_order");
            if (ack.result() == 1) {
                counts.refused(ack.detail());
                terminal(chunk, End.REFUSED);
            } else {
                chunk.acknowledged = true;
                if (!chunk.stopped) {
                    chunk.startClass = ack.detail();
                    chunk.deadline = now + FIRST_MILLIS[ack.detail()] + deliveryGap;
                    chunk.lastFrameAt = now;
                    if (received - credited == SpeechWire.WINDOW) {
                        chunk.pausedAt = now;
                        counts.stalled();
                    }
                }
            }
            return;
        }
        require(chunk.acknowledged, "ack_order");
        if (body instanceof SpeechWire.Samples samples) {
            int length = samples.bytes().length;
            require(received - credited + length <= SpeechWire.WINDOW, "window");
            received += length;
            chunk.receivedSamples += length / 2;
            if (chunk.stopped) {
                taken += length;
                credit();
            } else {
                chunk.pcm.addLast(samples.bytes());
                buffered += length;
                frameGap(chunk, now);
                chunk.heardPcm = true;
                chunk.deadline = now + PROGRESS_MILLIS + deliveryGap;
                if (received - credited == SpeechWire.WINDOW) {
                    chunk.pausedAt = now;
                    counts.stalled();
                }
                notifyAll();
            }
        } else if (body instanceof SpeechWire.Range range) {
            range(chunk, range);
        } else if (body instanceof SpeechWire.Done done) {
            require(chunk.stopped || done.outcome() != 1, "unsolicited_stop");
            require(done.samples() == chunk.receivedSamples, "sample_count");
            if (!chunk.stopped) {
                frameGap(chunk, now);
            }
            terminal(chunk, switch (done.outcome()) {
                case 0 -> done.samples() == 0 ? End.FAILED : End.COMPLETE;
                case 1 -> End.STOPPED;
                case 2 -> End.TRUNCATED;
                default -> End.FAILED;
            });
        }
    }

    private void range(Chunk chunk, SpeechWire.Range range) throws SpeechWire.InvalidFrame {
        require(range.end() <= chunk.textUnits, "range");
        int start = (int) range.start();
        int slot = start / 4;
        int shift = (start % 4) * 2;
        int count = (chunk.rangeCounts[slot] >>> shift) & 3;
        require(count < 3, "range_count");
        chunk.rangeCounts[slot] += (byte) (1 << shift);
        if (chunk.splitPairs.get(start) || chunk.splitPairs.get((int) range.end())) {
            return;
        }
        if (!chunk.stopped) {
            chunk.markers.put(start, range);
            notifyAll();
        }
    }

    private void frameGap(Chunk chunk, long now) {
        if (chunk.lastFrameAt >= 0 && chunk.pausedAt < 0) {
            counts.gap(now - chunk.lastFrameAt);
        }
        chunk.lastFrameAt = now;
    }

    private void terminal(Chunk chunk, End result) {
        answers.removeFirst();
        answerMemory -= chunk.answerMemory();
        if (open == chunk) {
            open = null;
        }
        end(chunk, result);
    }

    private void end(Chunk chunk, End result) {
        if (chunk.end == null) {
            chunk.end = result;
            counts.end(result);
            notifyAll();
        }
    }

    synchronized Output take(Chunk chunk) throws InterruptedException {
        while (true) {
            byte[] pcm = chunk.pcm.pollFirst();
            long through = chunk.acceptedSamples + (pcm == null ? 0 : pcm.length / 2);
            var ranges = new ArrayList<SpeechWire.Range>();
            for (var marker : chunk.markers.values()) {
                int start = (int) marker.start();
                if (marker.sample() < through && !chunk.forwarded.get(start)) {
                    chunk.forwarded.set(start);
                    ranges.add(marker);
                }
            }
            if (pcm != null || !ranges.isEmpty()) {
                ranges.sort(java.util.Comparator.comparingLong(SpeechWire.Range::sample));
                return new Output(pcm, ranges);
            }
            if (chunk.end != null) {
                return null;
            }
            clock.await(this, 1000);
        }
    }

    synchronized void consumed(Chunk chunk, int bytes, boolean accepted) {
        if (accepted) {
            chunk.acceptedSamples += bytes / 2;
        }
        buffered -= bytes;
        if (!closed) {
            taken += bytes;
            credit();
        }
    }

    synchronized Result result(Chunk chunk) {
        var result = new Result(chunk.end, SpeechCheckpoint.resumeOffset(chunk.markers.values(),
                chunk.acceptedSamples, SpeechWire.SAMPLE_RATE));
        discardOutput(chunk);
        return result;
    }

    synchronized void discardOutput(Chunk chunk) {
        if (outputChunk == chunk) {
            outputChunk = null;
        }
        while (!chunk.pcm.isEmpty()) {
            int bytes = chunk.pcm.removeFirst().length;
            taken += bytes;
            buffered -= bytes;
        }
        chunk.pcm = new ArrayDeque<>(0);
        chunk.markers.clear();
        chunk.forwarded = new BitSet();
        credit();
    }

    private void credit() {
        if (!closed && taken != offeredCredit && (taken - credited >= SpeechWire.MAX_PCM || buffered == 0)) {
            offeredCredit = taken;
            enqueue(frame(Kind.CREDIT, 0, 0, new SpeechWire.Credit(taken)), null, true);
        }
    }

    synchronized void stop(Object owner, boolean finish) {
        if (open != null && open.owner == owner) {
            Chunk chunk = open;
            if (!chunk.submitted && (writing == null || writing.chunk != chunk)) {
                pending.removeIf(write -> write.chunk == chunk);
                open = null;
                end(chunk, End.STOPPED);
            } else {
                stopChunk(chunk, 0, End.STOPPED);
            }
        }
        if (finish && !closed && waitingForStop(owner)) {
            long until = clock.millis() + FRAME_MILLIS;
            try {
                while (!closed && waitingForStop(owner)) {
                    long left = until - clock.millis();
                    if (left <= 0) {
                        close("write_deadline");
                        break;
                    }
                    clock.await(this, left);
                }
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
                close("write_interrupted");
            }
        }
    }

    private boolean waitingForStop(Object owner) {
        return isStop(writing, owner) || pending.stream().anyMatch(write -> isStop(write, owner));
    }

    private static boolean isStop(Write write, Object owner) {
        return write != null && write.frame.header().kind() == Kind.STOP && write.chunk.owner == owner;
    }

    private void stopChunk(Chunk chunk, long number, End result) {
        open = null;
        chunk.stopped = true;
        chunk.deadline = Long.MAX_VALUE;
        enqueue(frame(Kind.STOP, chunk.request, number, new SpeechWire.Stop()), chunk, false);
        if (result == End.STOPPED) {
            discardOutput(chunk);
        }
        end(chunk, result);
    }

    synchronized void tick() {
        if (!closed) {
            expire(compareTime());
        }
    }

    synchronized long timerDelay() {
        if (open == null || open.deadline == Long.MAX_VALUE) {
            return -1;
        }
        if (open.pausedAt >= 0) {
            return 1000;
        }
        return Math.max(1, Math.min(1000, open.deadline - clock.millis() + 1));
    }

    private void expire(long now) {
        Chunk chunk = open;
        if (chunk == null || chunk.pausedAt >= 0 || now <= chunk.deadline) {
            return;
        }
        if (!chunk.acknowledged) {
            counts.timedOut(4);
            close("ack_wait");
        } else {
            counts.timedOut(chunk.heardPcm ? 5 : chunk.startClass);
            stopChunk(chunk, chunk.number, End.TIMEOUT);
        }
    }

    private long compareTime() {
        long now = clock.millis();
        long gap = compared < 0 ? 0 : now - compared;
        if (gap > 2000 && open != null && open.deadline != Long.MAX_VALUE) {
            counts.pause(gap);
            open.deadline += gap;
            if (open.pausedAt >= 0) {
                open.pausedAt += gap;
            }
            if (open.lastFrameAt >= 0) {
                open.lastFrameAt += gap;
            }
        }
        compared = now;
        return now;
    }

    synchronized void close(String reason) {
        if (closed) {
            return;
        }
        closed = true;
        available = false;
        voices = List.of();
        counts.closed(reason);
        if (open != null) {
            end(open, End.LOSS);
            open = null;
        }
        pending.clear();
        writing = null;
        answers.clear();
        answerMemory = 0;
        lastOwner = null;
        notifyAll();
        signal.run();
    }

    private static void require(boolean condition, String reason) throws SpeechWire.InvalidFrame {
        if (!condition) {
            throw new SpeechWire.InvalidFrame(reason);
        }
    }
}
