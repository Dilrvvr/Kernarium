// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HexFormat;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;

import static android.kernarium.speech.SpeechWire.Kind;

final class SpeechSessionTest {
    private static final int RATE = SpeechWire.SAMPLE_RATE;

    private static final class Clock implements SpeechEngine.Clock {
        long time;
        CountDownLatch waiting;
        @Override public long millis() {
            return waiting == null ? time : TimeUnit.NANOSECONDS.toMillis(System.nanoTime());
        }
        @Override public void await(Object monitor, long millis) throws InterruptedException {
            if (waiting == null) {
                throw new AssertionError("unexpected blocking wait");
            }
            waiting.countDown();
            monitor.wait(millis);
        }
    }

    private static final class Rig {
        final Clock clock = new Clock();
        final SpeechSession session;
        final SpeechSession.Counts counts = new SpeechSession.Counts();
        final SpeechWire.FrameInput input = new SpeechWire.FrameInput();
        Object owner;
        SpeechSession.Chunk chunk;
        boolean touchExploration;

        Rig(int gap) {
            session = new SpeechSession(clock, () -> {}, () -> touchExploration, () -> Locale.JAPAN,
                    counts, gap);
        }

        void read(byte[] frame) throws Exception {
            input.accept(ByteBuffer.wrap(frame), session::receive);
        }

        void read(Kind kind, long request, long chunk, SpeechWire.Body body) throws Exception {
            read(bytes(kind, 1, request, chunk, body));
        }

        SpeechSession.Write write(Kind kind) {
            var write = session.nextWrite();
            check(write != null && write.frame.header().kind() == kind, "expected write " + kind);
            write.bytes.position(write.bytes.limit());
            session.written(write);
            return write;
        }

        void pair() throws Exception {
            write(Kind.HELLO_G);
            read(Kind.HELLO_H, 0, 0, new SpeechWire.HelloHost(1, 0, RATE, 1, 1, 0));
            check(write(Kind.READER).frame.body().equals(new SpeechWire.Reader(touchExploration ? 1 : 0)),
                    "the first READER did not report actual touch exploration");
            write(Kind.PREWARM);
            read(Kind.VOICES, 0, 0, new SpeechWire.Tags(java.util.List.of("en-US")));
            read(Kind.AVAIL, 0, 0, new SpeechWire.Availability(1, 0));
        }

        void submit(String text) {
            if (owner == null) {
                owner = new Object();
            }
            chunk = session.submit(owner, Locale.US, text, 100, 100);
        }

        SpeechSession.Write start(String text) {
            submit(text);
            check(chunk != null, "host speak was not admitted");
            return write(Kind.SPEAK);
        }

        void ack(int startClass) throws Exception {
            read(Kind.ACK, chunk.request, chunk.number, new SpeechWire.Ack(0, startClass));
        }

        void pcm(int length) throws Exception {
            read(Kind.PCM, chunk.request, chunk.number, new SpeechWire.Samples(new byte[length]));
        }

        void advance(long elapsed) {
            clock.time += elapsed;
            session.tick();
        }

        void consume(int bytes) throws Exception {
            var output = session.take(chunk);
            check(output != null && output.pcm().length == bytes, "wrong PCM");
            session.consumed(chunk, output.pcm().length, true);
        }
    }

    public static void main(String[] args) throws Exception {
        golden(Path.of(args[0]));
        timers();
        idleDoesNotPause();
        ackAndCreditGuards();
        clampRateAndPitch();
        lossAndCredit();
        ordering();
        finishWritesStop();
        finishWithdrawsZeroByteWrite();
        stoppedAnswers();
        lateRanges();
        markerWakesOutputWithoutAnotherFrame();
        readerAndLoad();
        rollover();
        versions();
        rangesAndRefusals();
        System.out.println("PASS guest speech session: absolute deadlines, ordering, ranges, credit and connection loss");
    }

    private static void golden(Path fixture) throws Exception {
        Map<String, byte[]> frames = new HashMap<>();
        int scenarios = 0;
        for (String line : Files.readAllLines(fixture)) {
            if (line.startsWith("frame ")) {
                String[] parts = line.substring(6).split(": ", 2);
                frames.put(parts[0], HexFormat.of().parseHex(parts[1]));
            } else if (line.startsWith("scenario ")) {
                String[] parts = line.substring(9).split(": ", 2);
                if (parts[0].contains("by=guest")) {
                    scenario(parts[0].split(" ")[0], parts[1], frames);
                    scenarios++;
                }
            }
        }
        check(scenarios >= 18, "missing guest scenarios");
        System.out.println("PASS guest speech session: " + scenarios + " golden scenarios");
    }

    private static void scenario(String name, String steps, Map<String, byte[]> frames) throws Exception {
        var rig = new Rig(0);
        boolean stopped = false;
        try {
            for (String step : steps.split(" ")) {
                switch (step) {
                    case "~speak", "~speak-emoji", "~speak-markup" -> {
                        rig.owner = new Object();
                        stopped = false;
                        rig.submit(switch (step) {
                            case "~speak-markup" -> "<speak>Hello.</speak>";
                            case "~speak-emoji" -> "😀 Hi.";
                            default -> "Hello.";
                        });
                    }
                    case "~stop" -> {
                        stopped = true;
                        rig.session.stop(rig.owner, false);
                    }
                    case "~load-language" -> rig.session.prewarm(Locale.JAPAN);
                    case "=close" -> check(rig.session.closed() && !rig.session.wantsWrite(), "connection stayed open");
                    case "=stay" -> check(!rig.session.closed() && !rig.session.wantsWrite(), "closed or wrote extra frame");
                    case "=local" -> check(rig.chunk != null && rig.session.result(rig.chunk).end() == SpeechSession.End.FAILED,
                            "empty render skipped eSpeak NG fallback");
                    default -> {
                        byte[] frame = frames.get(step.substring(1));
                        check(frame != null, "unknown step " + step);
                        if (step.startsWith("<")) {
                            rig.read(frame);
                            if (!stopped && !rig.session.closed() && frame[9] == (byte) Kind.PCM.code) {
                                rig.consume(frame.length - SpeechWire.HEADER);
                            }
                        } else {
                            var write = rig.session.nextWrite();
                            check(step.startsWith(">") && write != null, "no output at " + step);
                            check(Arrays.equals(SpeechWire.encode(write.frame), frame), "wrong wire output at " + step);
                            write.bytes.position(write.bytes.limit());
                            rig.session.written(write);
                        }
                    }
                }
            }
            System.out.println("PASS guest scenario " + name);
        } catch (AssertionError problem) {
            throw new AssertionError(name + ": " + problem.getMessage(), problem);
        }
    }

    private static void timers() throws Exception {
        int[] values = {150, 600, 303, 600};
        for (int gap : new int[] {0, 20}) {
            Rig waiting = new Rig(gap);
            waiting.pair();
            waiting.submit("whole chunk");
            waiting.advance(1200);
            check(!waiting.session.closed(), "ACK wait started before SPEAK write");
            waiting.write(Kind.SPEAK);
            waiting.advance(200 + gap);
            check(!waiting.session.closed(), "ACK timer fired at its boundary");
            waiting.advance(1);
            check(waiting.session.closed() && waiting.session.result(waiting.chunk).end() == SpeechSession.End.LOSS,
                    "missing ACK did not close for local fallback");
            for (int detail = 0; detail < values.length; detail++) {
                Rig first = new Rig(gap);
                first.pair();
                first.start("whole chunk");
                first.ack(detail);
                first.advance(values[detail] + gap);
                check(!first.session.wantsWrite(), "first output timer fired at its boundary");
                first.advance(1);
                check(first.write(Kind.STOP).frame.header().chunk() == 1, "timeout did not stop this chunk");
                check(first.session.result(first.chunk).end() == SpeechSession.End.TIMEOUT, "wrong timeout disposition");
                first.advance(300);
                check(!first.session.wantsWrite(), "timeout fired twice");
            }
            // A cold start can take longer than the 333 ms an earlier release waited for; this guest keeps listening.
            for (int detail : new int[] {1, 3}) {
                Rig slow = new Rig(gap);
                slow.pair();
                slow.start("whole chunk");
                slow.ack(detail);
                slow.advance(450 + gap);
                check(!slow.session.wantsWrite() && !slow.session.closed(), "a cold start of 450 ms timed out");
                slow.pcm(8);
                check(!slow.session.closed() && !slow.session.wantsWrite(), "a cold start of 450 ms ended the chunk");
            }
            Rig progress = new Rig(gap);
            progress.pair();
            progress.start("whole chunk");
            progress.ack(0);
            progress.pcm(8);
            progress.consume(8);
            progress.write(Kind.CREDIT);
            progress.advance(250 + gap);
            check(!progress.session.wantsWrite(), "progress timer fired at its boundary");
            progress.advance(1);
            progress.write(Kind.STOP);
        }
        Rig suspended = new Rig(0);
        suspended.pair();
        suspended.start("whole chunk");
        suspended.ack(0);
        suspended.advance(100);
        suspended.advance(2100);
        suspended.advance(50);
        check(!suspended.session.wantsWrite(), "a suspended guest spent its remaining time");
        suspended.advance(1);
        suspended.write(Kind.STOP);
    }

    private static void idleDoesNotPause() throws Exception {
        Rig rig = new Rig(0);
        rig.pair();
        rig.advance(6000);
        rig.start("whole chunk");
        rig.ack(0);
        rig.advance(2500);
        rig.pcm(8);
        rig.consume(8);
        rig.read(Kind.DONE, 1, 1, new SpeechWire.Done(0, 4));
        rig.session.result(rig.chunk);
        rig.advance(6000);
        var dump = new java.io.StringWriter();
        rig.counts.dump(new java.io.PrintWriter(dump));
        check(dump.toString().contains("hostPausedMillis=2500 "), "idle gaps inflated the paused timer count");
    }

    private static void ackAndCreditGuards() throws Exception {
        Rig duplicate = new Rig(0);
        duplicate.pair();
        duplicate.start("duplicate ACK");
        duplicate.ack(0);
        duplicate.ack(0);
        check(duplicate.session.closed(), "a duplicate ACK did not close the session");

        Rig full = new Rig(0);
        full.pair();
        full.start("stopped tail");
        full.ack(0);
        full.session.stop(full.owner, false);
        full.write(Kind.STOP);
        full.owner = new Object();
        full.start("next request");
        for (int index = 0; index < 4; index++) {
            full.read(Kind.PCM, 1, 1, new SpeechWire.Samples(new byte[SpeechWire.MAX_PCM]));
        }
        full.read(Kind.DONE, 1, 1, new SpeechWire.Done(1, SpeechWire.WINDOW / 2));
        full.ack(0);
        full.advance(200);
        full.write(Kind.CREDIT);
        check(!full.session.wantsWrite(), "first-output timer did not pause at the accepted ACK");
        full.advance(150);
        check(!full.session.wantsWrite(), "first-output timer fired at its boundary after credit");
        full.advance(1);
        full.write(Kind.STOP);

        Rig over = new Rig(0);
        over.pair();
        over.start("open chunk");
        over.ack(0);
        for (int index = 0; index < 4; index++) {
            over.pcm(SpeechWire.MAX_PCM);
        }
        over.pcm(2);
        check(over.session.closed(), "an open chunk evaded the credit window");
    }

    private static void clampRateAndPitch() throws Exception {
        for (int value : new int[] {0, 1000}) {
            Rig rig = new Rig(0);
            rig.pair();
            check(rig.session.submit(new Object(), Locale.US, "test", value, value) != null,
                    "out-of-range Android controls did not become valid wire values");
            var speak = (SpeechWire.Speak) rig.write(Kind.SPEAK).frame.body();
            int rate = value == 0 ? SpeechWire.MIN_RATE : SpeechWire.MAX_RATE;
            int pitch = value == 0 ? SpeechWire.MIN_PITCH : SpeechWire.MAX_PITCH;
            check(speak.rate() == rate && speak.pitch() == pitch, "wire rate or pitch was not clamped");
        }
    }

    private static void lossAndCredit() throws Exception {
        Rig full = new Rig(0);
        full.pair();
        full.start("one two three");
        full.ack(0);
        for (int index = 0; index < 4; index++) {
            full.pcm(SpeechWire.MAX_PCM);
        }
        full.advance(1000);
        check(!full.session.wantsWrite(), "a full credit window did not pause progress");
        full.consume(SpeechWire.MAX_PCM);
        full.advance(500);
        check(full.write(Kind.CREDIT).frame.body().equals(new SpeechWire.Credit(SpeechWire.MAX_PCM)),
                "credit did not count the consumed frame");
        full.advance(250);
        check(!full.session.wantsWrite(), "progress ran before the credit write");
        full.advance(1);
        full.write(Kind.STOP);

        Rig over = new Rig(0);
        over.pair();
        over.start("one two three");
        over.ack(0);
        for (int index = 0; index < 4; index++) {
            over.pcm(SpeechWire.MAX_PCM);
        }
        over.session.stop(over.owner, false);
        over.write(Kind.STOP);
        over.pcm(2);
        check(over.session.closed(), "a stopped chunk evaded the window");

        Rig lost = new Rig(0);
        lost.pair();
        lost.start("one two three");
        lost.ack(0);
        lost.read(Kind.RANGE, 1, 1, new SpeechWire.Range(4, 7, 5));
        lost.read(Kind.RANGE, 1, 1, new SpeechWire.Range(8, 13, 4300));
        lost.pcm(SpeechWire.MAX_PCM);
        lost.session.close("io");
        Rig next = new Rig(0);
        next.pair();
        lost.consume(SpeechWire.MAX_PCM);
        var prefix = lost.session.result(lost.chunk);
        check(prefix.end() == SpeechSession.End.LOSS && prefix.resume() == 4,
                "loss checkpoint omitted received PCM or used an early range");
        check(!lost.session.wantsWrite() && !next.session.wantsWrite(), "loss credited either connection");

        Rig discard = new Rig(0);
        discard.pair();
        discard.start("one two three");
        discard.ack(0);
        discard.pcm(8);
        discard.session.close("io");
        discard.session.discardOutput(discard.chunk);
        check(discard.session.take(discard.chunk) == null && !discard.session.wantsWrite(), "loss tail was not cancellable");
    }

    private static void ordering() throws Exception {
        Rig rig = new Rig(0);
        rig.pair();
        rig.start("one two three");
        rig.ack(0);
        rig.pcm(8);
        rig.advance(251);
        rig.write(Kind.STOP);
        check(rig.session.submit(rig.owner, Locale.US, "next", 100, 100) == null, "second host chunk during drain");
        rig.consume(8);
        rig.write(Kind.CREDIT);
        check(rig.session.result(rig.chunk).end() == SpeechSession.End.TIMEOUT, "lost timeout result");
        rig.submit("next");
        check(rig.chunk != null, "waited for wire DONE after a timeout");
        var next = rig.write(Kind.SPEAK);
        check(next.frame.header().request() == 1 && next.frame.header().chunk() == 2, "later chunk reused an id");
        rig.read(Kind.DONE, 1, 1, new SpeechWire.Done(1, 4));
        rig.ack(0);
        check(!rig.session.closed(), "stopped chunk's answer poisoned the next chunk");

        Rig stopped = new Rig(0);
        stopped.pair();
        stopped.submit("unsent");
        stopped.session.stop(stopped.owner, false);
        stopped.session.result(stopped.chunk);
        check(!stopped.session.wantsWrite(), "stop wrote on an unsent request");
        stopped.owner = new Object();
        check(stopped.start("new request").frame.header().request() == 1, "unsent request consumed an id");

        Rig withdrew = new Rig(0);
        withdrew.pair();
        withdrew.submit("unsent");
        withdrew.read(Kind.AVAIL, 0, 0, new SpeechWire.Availability(0, 2));
        check(withdrew.session.nextWrite() == null, "queued SPEAK crossed AVAIL off on the engine");
        check(withdrew.session.result(withdrew.chunk).end() == SpeechSession.End.REFUSED, "queued refusal lost");
    }

    private static void finishWritesStop() throws Exception {
        Rig rig = new Rig(0);
        rig.clock.waiting = new CountDownLatch(1);
        rig.pair();
        rig.start("open request");
        var finishing = new FutureTask<Void>(() -> {
            rig.session.stop(rig.owner, true);
            return null;
        });
        var thread = new Thread(finishing, "finish-speech-test");
        thread.setDaemon(true);
        thread.start();
        check(rig.clock.waiting.await(1, TimeUnit.SECONDS) && !finishing.isDone(), "finish returned before STOP write");
        var stop = rig.write(Kind.STOP);
        check(stop.frame.header().request() == 1 && stop.frame.header().chunk() == 0, "finish did not stop this request");
        finishing.get(1, TimeUnit.SECONDS);
    }

    private static void finishWithdrawsZeroByteWrite() throws Exception {
        Rig rig = new Rig(0);
        rig.clock.waiting = new CountDownLatch(1);
        rig.pair();
        rig.submit("unsent");
        var selected = rig.session.nextWrite();
        check(selected != null && selected.bytes.position() == 0, "test did not select the zero-byte SPEAK");
        var finishing = new FutureTask<Void>(() -> {
            rig.session.stop(rig.owner, true);
            return null;
        });
        var thread = new Thread(finishing, "finish-unsent-speech-test");
        thread.setDaemon(true);
        thread.start();
        check(rig.clock.waiting.await(1, TimeUnit.SECONDS), "finish did not wait for the writer");
        check(rig.session.nextWrite() == null, "zero-byte SPEAK or its STOP reached the writer");
        try {
            finishing.get(1, TimeUnit.SECONDS);
        } catch (java.util.concurrent.TimeoutException lostWake) {
            throw new AssertionError("finish did not wake when both writes were withdrawn", lostWake);
        }
        check(!rig.session.closed(), "withdrawal closed the connection");
    }

    private static void stoppedAnswers() throws Exception {
        Rig rig = new Rig(0);
        rig.pair();
        for (int request = 1; request <= 2; request++) {
            rig.owner = new Object();
            rig.start("first 😀");
            rig.session.stop(rig.owner, false);
            rig.write(Kind.STOP);
        }
        rig.owner = new Object();
        check(rig.start("third").frame.header().request() == 3, "two stopped answers prevented the next request");
        for (int request = 1; request <= 2; request++) {
            rig.read(Kind.ACK, request, 1, new SpeechWire.Ack(0, 0));
            rig.read(Kind.RANGE, request, 1, new SpeechWire.Range(0, 2, 0));
            rig.read(Kind.PCM, request, 1, new SpeechWire.Samples(new byte[8]));
            rig.read(Kind.DONE, request, 1, new SpeechWire.Done(1, 4));
        }
        rig.ack(0);
        rig.pcm(8);
        rig.consume(8);
        rig.read(Kind.DONE, 3, 1, new SpeechWire.Done(0, 4));
        check(rig.session.result(rig.chunk).end() == SpeechSession.End.COMPLETE && !rig.session.closed(),
                "stopped tails affected the third request");

        Rig buffered = new Rig(0);
        buffered.pair();
        buffered.start("buffered speech");
        buffered.ack(0);
        for (int index = 0; index < 100; index++) {
            buffered.pcm(2);
        }
        var formerQueue = buffered.chunk.pcm;
        buffered.session.stop(buffered.owner, false);
        check(buffered.chunk.pcm.isEmpty() && buffered.chunk.pcm != formerQueue,
                "a stopped answer kept the PCM queue's backing storage");

        Rig flooded = new Rig(0);
        flooded.pair();
        int admitted = 0;
        for (int index = 0; index < 700; index++) {
            flooded.owner = new Object();
            flooded.submit("test");
            if (flooded.chunk == null) {
                break;
            }
            flooded.write(Kind.SPEAK);
            flooded.session.stop(flooded.owner, false);
            flooded.write(Kind.STOP);
            admitted++;
        }
        check(admitted > 50 && admitted < 700 && !flooded.session.closed(),
                "stopped answer memory was unbounded or disconnected the host");
        flooded.read(Kind.ACK, 1, 1, new SpeechWire.Ack(1, 3));
        check(flooded.start("test").frame.header().request() == admitted + 1,
                "draining an answer did not restore admission");
    }

    private static void lateRanges() throws Exception {
        for (boolean loss : new boolean[] {false, true}) {
            Rig rig = new Rig(0);
            rig.pair();
            rig.start("one two three");
            rig.ack(0);
            rig.pcm(8192);
            rig.consume(8192);
            var marker = new SpeechWire.Range(4, 7, 500);
            rig.read(Kind.RANGE, 1, 1, marker);
            if (loss) {
                rig.session.close("io");
            } else {
                rig.read(Kind.DONE, 1, 1, new SpeechWire.Done(0, 4096));
            }
            var output = rig.session.take(rig.chunk);
            check(output != null && output.pcm() == null && output.ranges().equals(java.util.List.of(marker)),
                    "a late marker was lost after the last PCM was consumed");
            check(rig.session.take(rig.chunk) == null && rig.session.result(rig.chunk).resume() == 4,
                    "a late marker was repeated or omitted at the checkpoint");
        }
    }

    private static void markerWakesOutputWithoutAnotherFrame() throws Exception {
        Rig rig = new Rig(0);
        rig.clock.waiting = new CountDownLatch(1);
        rig.pair();
        rig.start("one two three");
        rig.ack(0);
        rig.pcm(8);
        rig.consume(8);
        var draining = new FutureTask<>(() -> rig.session.take(rig.chunk));
        var thread = new Thread(draining, "speech-marker-wake-test");
        thread.setDaemon(true);
        thread.start();
        check(rig.clock.waiting.await(1, TimeUnit.SECONDS), "output thread did not wait");
        var marker = new SpeechWire.Range(4, 7, 0);
        rig.read(Kind.RANGE, 1, 1, marker);
        try {
            check(draining.get(500, TimeUnit.MILLISECONDS).ranges().equals(java.util.List.of(marker)),
                    "the marker did not reach the waiting output");
        } catch (java.util.concurrent.TimeoutException lostWake) {
            throw new AssertionError("the marker did not wake the waiting output", lostWake);
        }
    }

    private static void readerAndLoad() throws Exception {
        Rig rig = new Rig(0);
        rig.touchExploration = true;
        rig.pair();
        rig.touchExploration = false;
        rig.session.touchChanged();
        check(rig.write(Kind.READER).frame.body().equals(new SpeechWire.Reader(0)), "READER change was lost");
        rig.session.touchChanged();
        check(!rig.session.wantsWrite(), "unchanged READER repeated");
        rig.session.prewarm(SpeechVoices.requested("eng", "USA", "synthetic"));
        check(rig.write(Kind.PREWARM).frame.body().equals(new SpeechWire.Tags(java.util.List.of("en-US"))),
                "loading a listed locale did not prewarm its reduced tag");
    }

    private static void rollover() throws Exception {
        for (boolean chunk : new boolean[] {false, true}) {
            Rig rig = new Rig(0);
            rig.pair();
            rig.owner = new Object();
            var number = SpeechSession.class.getDeclaredField(chunk ? "lastChunk" : "lastRequest");
            number.setAccessible(true);
            number.setLong(rig.session, 0xffffffffL);
            if (chunk) {
                var owner = SpeechSession.class.getDeclaredField("lastOwner");
                owner.setAccessible(true);
                owner.set(rig.session, rig.owner);
            }
            rig.submit("cannot wrap");
            check(rig.chunk == null && rig.session.closed(), "wire id wrapped");
        }
    }

    private static void versions() throws Exception {
        Rig rig = new Rig(0);
        rig.write(Kind.HELLO_G);
        byte[] first = bytes(Kind.HELLO_H, 1, 0, 0, new SpeechWire.ForeignHello(2, 3, new byte[] {42}));
        byte[] malformed = bytes(Kind.AVAIL, 0, 80, 90, new SpeechWire.Availability(5, 7));
        malformed[4] = 0;
        rig.read(ByteBuffer.allocate(first.length + malformed.length).put(first).put(malformed).array());
        check(!rig.session.closed() && !rig.session.wantsWrite() && rig.session.voices().isEmpty(),
                "foreign hello did not raw-drain its own read");
    }

    private static void rangesAndRefusals() throws Exception {
        Rig rig = new Rig(0);
        rig.pair();
        rig.start("one two three");
        rig.ack(0);
        rig.read(Kind.RANGE, 1, 1, new SpeechWire.Range(4, 7, 5000));
        rig.read(Kind.RANGE, 1, 1, new SpeechWire.Range(4, 7, 10));
        rig.pcm(SpeechWire.MAX_PCM);
        rig.consume(SpeechWire.MAX_PCM);
        rig.write(Kind.CREDIT);
        rig.read(Kind.DONE, 1, 1, new SpeechWire.Done(2, 4096));
        var result = rig.session.result(rig.chunk);
        check(result.end() == SpeechSession.End.TRUNCATED && result.resume() == 4, "marker replacement lost");
        check(rig.start("two three").frame.header().chunk() == 2, "truncation reused an id");
        rig.read(Kind.ACK, 1, 2, new SpeechWire.Ack(1, 5));
        check(rig.session.result(rig.chunk).end() == SpeechSession.End.REFUSED, "unavailable refusal lost");
        check(rig.start("later").frame.header().chunk() == 3, "refusal reused an id");
    }

    private static byte[] bytes(Kind kind, long generation, long request, long chunk, SpeechWire.Body body) {
        return SpeechWire.encode(new SpeechWire.Frame(new SpeechWire.Header(kind, generation, request, chunk), body));
    }

    private static void check(boolean condition, String reason) {
        if (!condition) {
            throw new AssertionError(reason);
        }
    }
}
