// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import android.os.PersistableBundle;
import android.text.style.TtsSpan;

import java.io.PrintWriter;
import java.io.StringWriter;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Delayed;
import java.util.concurrent.Executor;
import java.util.concurrent.FutureTask;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;

public final class SpeechEngineTest {
    private static final SpeechEngine.Format PCM = new SpeechEngine.Format(22050, 2, 1);
    private static final String SAMPLE = "A synthetic string to exercise the Android speech engine.";
    private static final long DEADLINE = 12215; // ceil(3 × 57 ÷ 14 × 1000)

    private static void check(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }

    private static final class Output implements SpeechEngine.Output {
        int begin;
        int bytes;
        int audioCalls;
        int terminal;
        boolean success;
        Runnable onAudio;
        final List<String> ranges = new ArrayList<>();

        @Override public boolean start(SpeechEngine.Format format) {
            check(PCM.equals(format), "format");
            ++begin;
            return true;
        }
        @Override public boolean audio(byte[] pcm, BooleanSupplier cancelled) {
            check(!cancelled.getAsBoolean() && begin == 1, "audio outside active synthesis");
            ++audioCalls;
            bytes += pcm.length;
            if (onAudio != null) {
                onAudio.run();
            }
            return true;
        }
        @Override public boolean stopped() { return false; }
        @Override public void range(int frames, int start, int end) {
            ranges.add(frames + ":" + start + ":" + end);
        }
        @Override public SpeechEngine.Outcome finished(boolean succeeded) {
            check(++terminal == 1, "second terminal call");
            success = succeeded;
            return succeeded ? SpeechEngine.Outcome.COMPLETED : SpeechEngine.Outcome.FAILED;
        }
    }

    private static final class DirectHost implements SpeechEngine.Host {
        private final SpeechSession session;
        private final SpeechWire.FrameInput codec = new SpeechWire.FrameInput();
        private final int outcome;
        private final int pcmBytes;
        private final List<String> texts = new ArrayList<>();
        boolean lateRange;
        boolean truncateAtStart;
        boolean refuseSuffix;
        SpeechWire.Range firstRange = new SpeechWire.Range(4, 7, 0);
        // When set, the first chunk gets these words and pcmBytes of audio, then the session is lost.
        List<SpeechWire.Range> lostAfter;

        DirectHost(Rig rig, int outcome, int pcmBytes) {
            this(rig, outcome, pcmBytes, true);
        }

        DirectHost(Rig rig, int outcome, int pcmBytes, boolean pair) {
            this.outcome = outcome;
            this.pcmBytes = pcmBytes;
            session = new SpeechSession(rig, () -> {}, () -> false, () -> Locale.US, new SpeechSession.Counts(), 0);
            flush();
            if (!pair) {
                return;
            }
            frame(SpeechWire.Kind.HELLO_H, 0, 0, new SpeechWire.HelloHost(1, 0, 22050, 1, 1, 0));
            frame(SpeechWire.Kind.VOICES, 0, 0, new SpeechWire.Tags(List.of("en-US")));
            frame(SpeechWire.Kind.AVAIL, 0, 0, new SpeechWire.Availability(1, 0));
            flush();
        }

        private void flush() {
            for (var write = session.nextWrite(); write != null; write = session.nextWrite()) {
                write.bytes.position(write.bytes.limit());
                session.written(write);
            }
        }

        private void frame(SpeechWire.Kind kind, long request, long chunk, SpeechWire.Body body) {
            try {
                byte[] data = SpeechWire.encode(new SpeechWire.Frame(new SpeechWire.Header(kind, 1, request, chunk), body));
                codec.accept(ByteBuffer.wrap(data), session::receive);
            } catch (IOException error) {
                throw new AssertionError(error);
            }
        }

        @Override public boolean paired() { return session.paired(); }

        @Override public boolean serves(Locale locale) { return session.serves(locale); }

        @Override public SpeechEngine.HostTicket submit(Object owner, Locale locale, String text, int rate, int pitch) {
            check(!truncateAtStart || texts.isEmpty(), "a zero-progress truncation was sent to the host again");
            var chunk = session.submit(owner, locale, text, rate, pitch);
            check(chunk != null, "could not submit test host chunk");
            flush();
            texts.add(text);
            if (refuseSuffix && texts.size() > 1) {
                frame(SpeechWire.Kind.ACK, chunk.request, chunk.number, new SpeechWire.Ack(1, 1));
                return new SpeechEngine.HostTicket(session, chunk);
            }
            frame(SpeechWire.Kind.ACK, chunk.request, chunk.number, new SpeechWire.Ack(0, 0));
            if (lostAfter != null) {
                for (var range : lostAfter) {
                    frame(SpeechWire.Kind.RANGE, chunk.request, chunk.number, range);
                }
                for (int sent = 0; sent < pcmBytes; sent += SpeechWire.MAX_PCM) {
                    frame(SpeechWire.Kind.PCM, chunk.request, chunk.number,
                            new SpeechWire.Samples(new byte[Math.min(SpeechWire.MAX_PCM, pcmBytes - sent)]));
                }
                session.close("io");
                return new SpeechEngine.HostTicket(session, chunk);
            }
            if (pcmBytes > 0) {
                if (texts.size() == 1 && !lateRange) {
                    frame(SpeechWire.Kind.RANGE, chunk.request, chunk.number, firstRange);
                }
                frame(SpeechWire.Kind.PCM, chunk.request, chunk.number, new SpeechWire.Samples(new byte[pcmBytes]));
            }
            if (!lateRange) {
                finish(chunk, texts.size() == 1 ? outcome : 0);
            }
            return new SpeechEngine.HostTicket(session, chunk);
        }

        void finish(long request, long chunk, int result) {
            frame(SpeechWire.Kind.DONE, request, chunk, new SpeechWire.Done(result, pcmBytes / 2));
        }

        void finish(SpeechSession.Chunk chunk, int result) {
            finish(chunk.request, chunk.number, result);
        }

        @Override public void stop(Object owner, boolean finish) {
            session.stop(owner, false);
            flush();
        }
    }

    private static void hostRouting() {
        try (Rig rig = new Rig()) {
            rig.initResult = false;
            rig.engine.start();
            var host = new DirectHost(rig, 0, 8);
            rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
            var output = rig.request("one two three", 100, false);
            check(output.success && output.begin == 1 && output.terminal == 1 && output.bytes == 8
                    && rig.texts.isEmpty(), "unusable eSpeak gated an eligible host run");
        }
        try (Rig rig = new Rig()) {
            rig.engine.start();
            var host = new DirectHost(rig, 3, 8192);
            rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
            rig.submit = id -> {
                rig.events.begin(id, PCM);
                FileRangeForwarder.deliver((start, end, frame) -> rig.events.range(id, start, end, frame), 0, 0, 3);
                rig.events.audio(id, new byte[12]);
                rig.events.finished(id, true);
            };
            var output = rig.request("one two three", 100, false);
            check(output.success && output.begin == 1 && output.terminal == 1 && output.bytes == 8204,
                    "fallback did not continue the same framework output");
            check(rig.texts.equals(List.of("two three")), "fallback did not start at the accepted checkpoint");
            check(output.ranges.equals(List.of("0:4:7", "4096:4:7")), "range offsets lost the host prefix");
        }
        try (Rig rig = new Rig()) {
            rig.engine.start();
            var host = new DirectHost(rig, 2, 8192);
            rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
            var output = rig.request("one two three", 100, false);
            check(output.success && output.bytes == 16384 && output.begin == 1 && output.terminal == 1
                    && host.texts.equals(List.of("one two three", "two three")) && rig.texts.isEmpty(),
                    "truncation did not send the suffix as the next host chunk");
        }
        try (Rig rig = new Rig()) {
            rig.engine.start();
            var host = new DirectHost(rig, 0, 0);
            rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
            rig.submit = id -> {
                rig.events.begin(id, PCM);
                FileRangeForwarder.Dispatcher dispatch = (start, end, frame) -> rig.events.range(id, start, end, frame);
                FileRangeForwarder.deliver(dispatch, 0, 0, 3);
                FileRangeForwarder.deliver(dispatch, 4, 4, 7);
                rig.events.audio(id, new byte[12]);
                rig.events.finished(id, true);
            };
            var output = rig.request("one two three", 100, false);
            check(output.success && output.bytes == 12 && rig.texts.equals(List.of("one two three")),
                    "empty host completion did not delegate the whole chunk");
            check(output.ranges.equals(List.of("0:0:3", "4:4:7")),
                    "zero-progress fallback lost the file callback's word ranges");
        }
        System.out.println("PASS file callback ranges reach zero-progress and checkpoint fallback");
        try (Rig rig = new Rig()) {
            rig.engine.start();
            var host = new DirectHost(rig, 2, 0);
            host.truncateAtStart = true;
            rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
            var output = rig.request("one two three", 100, false);
            check(output.success && host.texts.equals(List.of("one two three"))
                    && rig.texts.equals(List.of("one two three")), "zero-progress truncation did not fall back once");
        }
        for (boolean loss : new boolean[] {false, true}) {
            try (Rig rig = new Rig()) {
                rig.engine.start();
                var host = new DirectHost(rig, 0, 8192);
                host.lateRange = true;
                rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
                var output = new Output();
                output.onAudio = () -> {
                    output.onAudio = null;
                    host.frame(SpeechWire.Kind.RANGE, 1, 1, new SpeechWire.Range(4, 7, 0));
                    if (loss) {
                        host.session.close("io");
                    } else {
                        host.finish(1, 1, 0);
                    }
                };
                rig.request("one two three", 100, false, output);
                check(output.success && output.ranges.equals(List.of("0:4:7")), "late range never reached the callback");
                check(rig.texts.equals(loss ? List.of("two three") : List.of()), "late range lost the loss checkpoint");
            }
        }
        try (Rig rig = new Rig()) {
            rig.engine.start();
            var host = new DirectHost(rig, 0, 0);
            rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
            var text = new SpeechLanguagesTest.SpannedText("+123", new TtsSpan(TtsSpan.TYPE_TELEPHONE,
                    new PersistableBundle()), 0, 4);
            var output = rig.request(text, 100, false);
            check(output.success && host.texts.equals(List.of("123"))
                    && rig.texts.stream().map(Object::toString).toList().equals(List.of("+123")),
                    "zero-progress fallback did not send the full original telephone text");
        }
        for (boolean truncate : new boolean[] {false, true}) {
            try (Rig rig = new Rig()) {
                rig.engine.start();
                var host = new DirectHost(rig, truncate ? 2 : 3, 8192);
                host.firstRange = new SpeechWire.Range(4, 5, 1000);
                host.refuseSuffix = truncate;
                rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
                String original = "555 ext. 9";
                var text = new SpeechLanguagesTest.SpannedText(original, new TtsSpan(TtsSpan.TYPE_TELEPHONE,
                        new PersistableBundle()), 0, original.length());
                var output = rig.request(text, 100, false);
                check(output.success && output.terminal == 1 && output.ranges.equals(List.of("1000:9:10"))
                        && host.texts.equals(truncate ? List.of("555 9", "9") : List.of("555 9"))
                        && rig.texts.stream().map(Object::toString).toList().equals(List.of("9")),
                        "positive telephone checkpoint did not resume at the original digit");
            }
        }
        System.out.println("PASS telephone fallback preserves the original interval at zero progress and resumes at a spoken checkpoint");
        unpairedRouting();
        System.out.println("PASS speech engine host routing: dormant inner engine, checkpoint fallback and truncation");
        System.out.println("PASS unpaired inner submissions, late output ranges and original telephone fallback");
    }

    // Words of "one two three" at 0, 0.2 and 0.4 s of host audio; 100 ms of it is 2205 samples.
    private static void partialUtterances() {
        var words = List.of(new SpeechWire.Range(0, 3, 0), new SpeechWire.Range(4, 7, 4410),
                new SpeechWire.Range(8, 13, 8820));
        var none = List.<SpeechWire.Range>of();
        // Before the first sample.
        resumes("one two three", words, 0, "one two three");
        resumes("one two three", none, 0, "one two three");
        // In the middle of a word.
        resumes("one two three", words, 6614, "one two three");
        resumes("one two three", words, 6615, "two three");
        resumes("one two three", none, 6615, "one two three");
        // After the last word's start.
        resumes("one two three", words, 11025, "three");
        resumes("one two three", none, 11025, "one two three");
        // Words the voice gives one position, and a word that starts inside another.
        resumes("one two three", List.of(words.get(0), words.get(1), new SpeechWire.Range(8, 13, 4410)),
                6615, "two three");
        resumes("one two three", List.of(words.get(0), words.get(1), new SpeechWire.Range(5, 13, 8820)),
                11025, "two three");
        stopDuringHandOver(words);
        System.out.println("PASS partial host utterances resume at a word the listener has not missed");
    }

    private static void resumes(String text, List<SpeechWire.Range> words, int samples, String rest) {
        try (Rig rig = new Rig()) {
            rig.engine.start();
            var host = new DirectHost(rig, 0, 2 * samples);
            host.lostAfter = words;
            rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
            var output = rig.request(text, 100, false);
            var spoken = rig.texts.stream().map(Object::toString).toList();
            check(output.success && output.begin == 1 && output.terminal == 1 && output.bytes == 2 * samples + 12,
                    "a lost host utterance did not finish on one output");
            check(spoken.equals(List.of(rest)), "resumed with " + spoken + " after " + samples + " samples, not " + rest);
        }
    }

    private static void stopDuringHandOver(List<SpeechWire.Range> words) {
        try (Rig rig = new Rig()) {
            rig.engine.start();
            var host = new DirectHost(rig, 0, 2 * 6615);
            host.lostAfter = words;
            rig.engine.attachHost(host, ignored -> null, () -> Locale.US);
            var output = new Output();
            output.onAudio = () -> {
                output.onAudio = null;
                rig.engine.stop(rig.requestIdentity);
            };
            rig.request("one two three", 100, false, output);
            check(!output.success && output.terminal == 0 && rig.texts.isEmpty(),
                    "a stopped utterance went on in the fallback engine");
        }
    }

    private static void unpairedRouting() {
        try (Rig baseline = new Rig(); Rig held = new Rig()) {
            baseline.engine.start();
            held.engine.start();
            var host = new DirectHost(held, 0, 8, false);
            held.engine.attachHost(host, ignored -> null, () -> Locale.US);
            for (String text : List.of("", "ກ", "a 中文", "<speak>test</speak>")) {
                baseline.texts.clear();
                held.texts.clear();
                Output expected = baseline.request(text, 100, false);
                Output actual = held.request(text, 100, false);
                check(actual.success == expected.success && actual.bytes == expected.bytes
                        && held.texts.equals(baseline.texts) && held.texts.equals(List.of(text))
                        && host.texts.isEmpty(), "unpaired routing changed the stage-2a submission");
            }
        }
    }

    private static final class ManualTimers extends ScheduledThreadPoolExecutor {
        private static final class Alarm extends FutureTask<Void> implements ScheduledFuture<Void> {
            final long millis;

            Alarm(Runnable operation, long millis) {
                super(operation, null);
                this.millis = millis;
            }

            @Override public long getDelay(TimeUnit unit) { return unit.convert(millis, TimeUnit.MILLISECONDS); }
            @Override public int compareTo(Delayed other) {
                return Long.compare(millis, other.getDelay(TimeUnit.MILLISECONDS));
            }
        }

        private final ArrayDeque<Alarm> alarms = new ArrayDeque<>();

        ManualTimers() { super(1); }

        @Override public synchronized ScheduledFuture<?> schedule(Runnable operation, long delay, TimeUnit unit) {
            Alarm alarm = new Alarm(operation, unit.toMillis(delay));
            alarms.add(alarm);
            return alarm;
        }

        synchronized Alarm next() {
            while (!alarms.isEmpty() && alarms.peek().isCancelled()) {
                alarms.remove();
            }
            return alarms.remove();
        }
    }

    private static final class Rig implements AutoCloseable, SpeechEngine.Clock, SpeechEngine.ClientFactory {
        final ManualTimers timers = new ManualTimers();
        final SpeechEngine engine;
        final List<String> ids = new ArrayList<>();
        final List<Integer> rates = new ArrayList<>();
        final List<CharSequence> texts = new ArrayList<>();
        final Object requestIdentity = new Object();
        volatile long now;
        int connects;
        int disconnects;
        int stops;
        boolean stopResult = true;
        Consumer<Boolean> init;
        Boolean initResult = true;
        SpeechEngine.Events events;
        SpeechEngine.Events oldEvents;
        Consumer<String> submit = id -> {
            events.begin(id, PCM);
            events.audio(id, new byte[12]);
            events.finished(id, true);
        };
        boolean accept = true;
        Runnable await;
        boolean realWait;

        Rig() { this(Runnable::run); }

        Rig(Executor worker) {
            engine = new SpeechEngine(this, worker, timers, this);
        }

        @Override public long millis() { return now; }

        @Override public void await(Object monitor, long millis) throws InterruptedException {
            check(millis > 0, "wait attempted at or after the deadline");
            Runnable action = await;
            await = null;
            if (action == null) {
                if (realWait) {
                    monitor.wait(millis);
                } else {
                    now += millis;
                }
            } else {
                action.run();
            }
        }

        @Override public SpeechEngine.Client connect(Consumer<Boolean> initialized, SpeechEngine.Events listener) {
            ++connects;
            init = initialized;
            oldEvents = events;
            events = listener;
            if (initResult != null) {
                init.accept(initResult);
            }
            return new SpeechEngine.Client() {
                @Override public boolean submit(CharSequence text, Locale locale, int rate, int pitch,
                        String id, BooleanSupplier submitted) {
                    ids.add(id);
                    rates.add(rate);
                    texts.add(text);
                    check(locale.equals(Locale.US) && pitch == 93, "inner arguments");
                    check(submitted.getAsBoolean(), "chunk was already cancelled");
                    submit.accept(id);
                    return accept;
                }
                @Override public boolean stop() { ++stops; return stopResult; }
                @Override public void shutdown() { ++disconnects; }
                @Override public String engine() { return SpeechEngine.ESPEAK; }
            };
        }

        Output request() { return request(SAMPLE, 100, false); }

        Output request(CharSequence text, int rate, boolean nested) {
            Output output = new Output();
            request(text, rate, nested, output);
            return output;
        }

        void request(CharSequence text, int rate, boolean nested, Output output) {
            engine.synthesize(requestIdentity, new SpeechEngine.Request(text, Locale.US, rate, 93, nested), output);
        }

        void advanceComparisons(long end) {
            while (now < end) {
                now = Math.min(now + 1000, end);
                counter("nowMillis");
            }
        }

        long counter(String key) {
            StringWriter text = new StringWriter();
            engine.dump(new PrintWriter(text));
            check(!text.toString().contains(SAMPLE) && !text.toString().contains(SpeechEngine.ESPEAK),
                    "dump disclosed synthesis input or package");
            for (String entry : text.toString().split("\\s+")) {
                check(entry.matches("[a-zA-Z]+=[0-9]+"), "dump contained a nonnumeric value");
                if (entry.startsWith(key + "=")) {
                    return Long.parseLong(entry.substring(key.length() + 1));
                }
            }
            throw new AssertionError("missing " + key);
        }

        @Override public void close() {
            engine.close();
            timers.shutdownNow();
        }
    }

    private static void speechChunks() {
        String text = "An opening sentence with enough words. A clause with a comma, then another clause. "
                .repeat(72).substring(0, 4000);
        for (int rate : new int[] {10, 20, 50, 99, 100, 200, 600}) {
            SpeechChunks chunks = new SpeechChunks(text, Locale.US, rate);
            StringBuilder recovered = new StringBuilder();
            while (chunks.hasNext()) {
                CharSequence chunk = chunks.next();
                check(chunk.length() <= Math.max(30, Math.min(rate, 100) * 3), "chunk is too long");
                check(chunk.length() >= 30 || !chunks.hasNext(), "nonfinal chunk below the floor");
                recovered.append(chunk);
                check(recovered.length() <= text.length(), "chunker failed to advance");
            }
            check(text.contentEquals(recovered), "chunks did not reconstruct the input");
        }
        String first = "An opening sentence with enough words. ";
        check(new SpeechChunks(first + "x".repeat(400), Locale.US, 50).next().equals(first),
                "sentence break");
        String clause = "An opening clause with enough words,";
        check(new SpeechChunks(clause + "x".repeat(400), Locale.US, 50).next().equals(clause),
                "clause break");
        check(new SpeechChunks("x".repeat(29) + "😀more", Locale.US, 10).next().length() == 29,
                "must not divide a surrogate pair");
        check(SpeechChunks.deadlineMillis(1, 600) == 2000, "deadline floor");
        check(SpeechChunks.deadlineMillis(30, 10) == 64286, "slow deadline");
        check(SpeechChunks.deadlineMillis(SAMPLE.length(), 100) == DEADLINE, "fixture deadline");
    }

    private static void markup() {
        for (String text : List.of("<speak>", "<speak", "<speaker>", "<?xml version=\"1.0\"?>\n <speak>")) {
            check(SpeechChunks.isMarkup(text), "missed eSpeak markup prefix");
        }
        for (String text : List.of(" <speak>", "<?xml version=\"1.0\"?> hello", "<?xml <speak>",
                "＜speak>", "")) {
            check(!SpeechChunks.isMarkup(text), "plain text was classified as markup");
        }
        for (String plain : List.of("An opening sentence that is long enough to be a candidate. <speak>"
                        + "x".repeat(530), "x".repeat(300) + "<?xml?><speak>" + "y".repeat(300),
                "x".repeat(30) + "<speak>" + "y".repeat(40))) {
            for (int rate : List.of(10, 100)) {
                var chunks = new SpeechChunks(plain, Locale.US, rate);
                var reconstructed = new StringBuilder();
                while (chunks.hasNext()) {
                    CharSequence chunk = chunks.next();
                    check(!SpeechChunks.isMarkup(chunk) && !chunk.toString().startsWith("<?xml"),
                            "plain cut created a markup request");
                    reconstructed.append(chunk);
                }
                check(plain.contentEquals(reconstructed), "plain markup-like text changed");
            }
        }
        String whole = "<speak>" + "x".repeat(3985) + "</speak>";
        String prosody = "<speak><prosody rate=\"x-slow\">" + "a".repeat(428) + ". "
                + "b".repeat(428) + ".</prosody></speak>";
        try (Rig rig = new Rig()) {
            rig.engine.start();
            for (int rate : new int[] {10, 100, 600}) {
                check(rig.request(whole, rate, false).success && rig.texts.remove(0) == whole && rig.texts.isEmpty(),
                        "long markup was not submitted once unchanged");
                check(rig.counter("lastDeadlineMillis") == (rate == 600 ? 142858 : 285000), "markup deadline");
            }
            check(rig.request(prosody, 100, false).success && rig.texts.equals(List.of(prosody)),
                    "prosody spanning sentences was divided");
        }
    }

    private static void deadlineAndStaleId() {
        try (Rig rig = new Rig()) {
            rig.engine.start();
            rig.submit = id -> {};
            rig.await = () -> {
                rig.advanceComparisons(DEADLINE - 1);
                check(rig.counter("deadline") == 0 && rig.stops == 0, "early deadline");
                rig.await = () -> {
                    check(rig.stops == 0, "deadline fired one millisecond early");
                    ++rig.now;
                };
            };
            Output timedOut = rig.request();
            check(timedOut.terminal == 1 && !timedOut.success && rig.now == DEADLINE, "deadline terminal");
            check(rig.stops == 1 && rig.counter("deadline") == 1, "timeout stop and counter");
            String staleId = rig.ids.get(0);
            rig.submit = id -> {
                rig.oldEvents.begin(staleId, PCM);
                rig.oldEvents.audio(staleId, new byte[100]);
                rig.oldEvents.finished(staleId, false);
                rig.events.begin(id, PCM);
                rig.events.audio(id, new byte[8]);
                rig.events.finished(id, true);
            };
            Output rebuilt = rig.request();
            check(rebuilt.success && rebuilt.terminal == 1 && rebuilt.bytes == 8, "stale callbacks or failed rebuild");
            check(rig.connects == 2 && rig.disconnects == 1 && rig.counter("rebuilds") == 1,
                    "next request must rebuild once");
        }
    }

    private static void lostAndCancelled() {
        try (Rig rig = new Rig()) {
            rig.engine.start();
            rig.submit = id -> {
                rig.events.begin(id, PCM);
                rig.events.audio(id, new byte[8]);
                rig.events.finished(id, true);
                rig.accept = false;
            };
            // The first terminal outcome is success even if a subsequent cue says error.
            Output first = rig.request();
            check(first.success && first.bytes == 8, "committed chunk changed outcome");
            rig.accept = true;
            rig.submit = id -> {
                if (rig.ids.size() % 2 == 0) {
                    rig.events.begin(id, PCM);
                    rig.events.audio(id, new byte[8]);
                    rig.events.finished(id, true);
                } else {
                    rig.accept = false;
                }
            };
            Output error = rig.request("x".repeat(350), 100, false);
            check(!error.success && error.terminal == 1 && error.bytes == 0 && rig.now == 0,
                    "inner error must immediately discard older queued audio");
            check(rig.counter("innerError") == 1, "inner error counter");
        }

        for (String ending : List.of("packageChange", "clientReport", "cancelled")) {
            try (Rig rig = new Rig()) {
                rig.engine.start();
                rig.submit = id -> {};
                rig.await = () -> {
                    switch (ending) {
                        case "packageChange" -> rig.engine.packageChanged(false, false);
                        case "clientReport" -> rig.events.finished(rig.ids.get(0), false);
                        case "cancelled" -> rig.engine.stop(rig.requestIdentity);
                        default -> throw new AssertionError(ending);
                    }
                };
                Output output = rig.request();
                check(output.terminal == (ending.equals("cancelled") ? 0 : 1) && !output.success,
                        "wrong terminal outcome for " + ending);
                rig.events.finished(rig.ids.get(0), true);
                rig.now = DEADLINE + 1;
                check(rig.counter(ending) == 1 && rig.counter("deadline") == 0,
                        "ending repeated after a late callback");
                if (ending.equals("cancelled")) {
                    check(rig.stops == 1, "cancel did not stop the inner job");
                }
            }
        }
    }

    private static void unavailable() {
        try (Rig rig = new Rig()) {
            rig.initResult = false;
            rig.engine.start();
            check(!rig.request().success && rig.connects == 2 && rig.now == 0,
                    "initial client error must be rebuilt by the first request");
            check(!rig.request().success && rig.connects == 2 && rig.now == 0,
                    "failed rebuild must enter cooldown");
        }

        try (Rig rig = new Rig()) {
            rig.initResult = null;
            rig.engine.start();
            rig.await = () -> rig.now = 1999;
            Output timedOut = rig.request();
            check(!timedOut.success && rig.now == 2000, "init timed out at wrong time");
            rig.init.accept(true);
            rig.initResult = false;
            check(!rig.request().success && rig.now == 2000 && rig.connects == 2,
                    "stale init was accepted or first timeout did not become suspect");
            rig.now = 11_999;
            check(!rig.request().success && rig.connects == 2, "early retry");
            ++rig.now;
            check(!rig.request().success && !rig.request().success && rig.connects == 3,
                    "unusable retry budget");
            rig.initResult = true;
            rig.engine.packageChanged(true, false);
            check(rig.request().success && rig.now == 12_000 && rig.connects == 4,
                    "package change bypassed cooldown");
        }

        try (Rig rig = new Rig()) {
            rig.engine.start();
            rig.engine.packageChanged(false, false);
            rig.now = 9999;
            check(!rig.request().success && rig.connects == 1, "disable retried before cooldown");
            rig.now = 10000;
            check(rig.request().success && rig.connects == 2, "disable never retried after cooldown");
            rig.engine.packageChanged(true, true);
            check(rig.request().success && rig.connects == 3, "ready client did not reload on replacement");
        }
    }

    private static void queuedWorker() throws Exception {
        var work = new ArrayDeque<Runnable>();
        try (Rig rig = new Rig(work::add)) {
            rig.engine.start();
            work.remove().run();
            rig.stopResult = false;
            rig.submit = id -> {};
            // Work for A has reached the inner engine. Leave its stop pending while B queues.
            rig.await = () -> {
                work.remove().run();
                rig.engine.stop(rig.requestIdentity);
            };
            check(rig.request().terminal == 0 && rig.ids.size() == 1, "did not queue A's stop");
            rig.await = () -> work.remove().run();
            check(!rig.request().success && rig.now == 0 && rig.ids.size() == 1 && rig.counter("deadline") == 0,
                    "B failed to resolve promptly after the queued stop made the client suspect");
        }
        var delayed = new LinkedBlockingQueue<Runnable>();
        try (Rig rig = new Rig(delayed::add)) {
            rig.engine.start();
            takeWorker(delayed).run();
            rig.realWait = true;
            var workerEntered = new CountDownLatch(1);
            var release = new CountDownLatch(1);
            rig.submit = id -> {
                workerEntered.countDown();
                awaitBarrier(release);
            };
            var stalled = new FutureTask<Output>(rig::request);
            startThread(stalled);
            Thread worker = startThread(takeWorker(delayed));
            var slot = SpeechEngine.class.getDeclaredField("pendingSend");
            slot.setAccessible(true);
            try {
                awaitBarrier(workerEntered);
                rig.engine.stop(rig.requestIdentity);
                check(stalled.get(1, TimeUnit.SECONDS).terminal == 0, "stalled request did not stop");
                rig.realWait = false;
                for (int i = 0; i < 1000; i++) {
                    rig.await = () -> rig.engine.stop(rig.requestIdentity);
                    check(rig.request().terminal == 0, "framework stop sent another terminal");
                    check(slot.get(rig.engine) == null, "cancelled request still occupies the send slot");
                    check(delayed.size() <= 1, "requests accumulated work behind the client barrier");
                }
            } finally {
                release.countDown();
                worker.join(1500);
            }
            check(!worker.isAlive() && delayed.isEmpty() && rig.ids.size() == 1 && rig.stops == 1,
                    "worker did not coalesce the stop and discard cancelled sends");
        }
    }

    private static Thread startThread(Runnable action) {
        Thread thread = new Thread(action, "speech test barrier");
        thread.setDaemon(true);
        thread.start();
        return thread;
    }

    private static Runnable takeWorker(LinkedBlockingQueue<Runnable> work) throws InterruptedException {
        Runnable task = work.poll(1, TimeUnit.SECONDS);
        check(task != null, "worker did not queue a task");
        return task;
    }

    private static void awaitBarrier(CountDownLatch barrier) {
        try {
            check(barrier.await(3, TimeUnit.SECONDS), "test barrier stuck");
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            throw new AssertionError(interrupted);
        }
    }

    private static void discardOlderPcm() throws Exception {
        for (boolean timeout : new boolean[] {true, false}) {
            var work = new LinkedBlockingQueue<Runnable>();
            try (Rig rig = new Rig(work::add)) {
                rig.realWait = true;
                rig.engine.start();
                takeWorker(work).run();
                rig.submit = id -> {
                    if (rig.ids.size() == 1) {
                        rig.events.begin(id, PCM);
                        for (int i = 0; i < 10; i++) {
                            rig.events.audio(id, new byte[8]);
                        }
                        rig.events.finished(id, true);
                    } else {
                        rig.accept = timeout;
                    }
                };
                var output = new Output();
                var blocked = new CountDownLatch(1);
                var resume = new CountDownLatch(1);
                output.onAudio = () -> {
                    blocked.countDown();
                    awaitBarrier(resume);
                };
                var rendering = new FutureTask<Void>(() -> {
                    rig.request("x".repeat(398), 100, false, output);
                    return null;
                });
                startThread(rendering);
                try {
                    Runnable first = takeWorker(work);
                    synchronized (rig.engine) {
                        first.run();
                    }
                    awaitBarrier(blocked);
                    takeWorker(work).run();
                    if (timeout) {
                        rig.advanceComparisons(rig.counter("lastDeadlineAtMillis"));
                        rig.timers.next().run();
                        takeWorker(work).run(); // The deadline queues the client's stop.
                    }
                    check(rig.counter(timeout ? "deadline" : "innerError") == 1,
                            "pipelined second chunk did not end while output blocked");
                    var run = SpeechEngine.class.getDeclaredField("run");
                    run.setAccessible(true);
                    Object active = run.get(rig.engine);
                    var draining = active.getClass().getDeclaredField("draining");
                    draining.setAccessible(true);
                    Object older = draining.get(active);
                    var pcm = older.getClass().getDeclaredField("pcm");
                    pcm.setAccessible(true);
                    check(((ArrayDeque<?>) pcm.get(older)).isEmpty(), "older PCM retained after second chunk failed");
                } finally {
                    resume.countDown();
                }
                rendering.get(1, TimeUnit.SECONDS);
                check(output.audioCalls == 1 && !output.success && output.terminal == 1,
                        "pipelined failure delivered more audio or the wrong terminal");
            }
        }
    }

    private static void deadlineEvents() {
        for (String event : List.of("done", "error", "audio", "begin", "package", "submit")) {
            for (boolean onTime : new boolean[] {false, true}) {
                try (Rig rig = new Rig()) {
                    rig.engine.start();
                    Runnable deliver = () -> {
                        rig.advanceComparisons(DEADLINE - (onTime ? 1 : 0));
                        String id = rig.ids.get(0);
                        switch (event) {
                            case "done" -> rig.events.finished(id, true);
                            case "error" -> rig.events.finished(id, false);
                            case "audio" -> {
                                rig.events.audio(id, new byte[4]);
                                rig.events.finished(id, true);
                            }
                            case "begin" -> {
                                rig.events.begin(id, PCM);
                                rig.events.finished(id, true);
                            }
                            case "package" -> rig.engine.packageChanged(false, false);
                            case "submit" -> rig.accept = false;
                            default -> throw new AssertionError(event);
                        }
                    };
                    rig.submit = id -> {
                        if (!event.equals("begin")) {
                            rig.events.begin(id, PCM);
                        }
                        if (event.equals("submit")) {
                            deliver.run();
                        } else {
                            rig.await = deliver;
                        }
                    };
                    Output output = rig.request();
                    boolean success = onTime && List.of("done", "audio", "begin").contains(event);
                    check(output.terminal == 1 && output.success == success, "terminal at deadline for " + event);
                    check(rig.counter("deadline") == (onTime ? 0 : 1) && rig.stops == (onTime ? 0 : 1),
                            "late event beat deadline for " + event);
                }
            }
        }
        try (Rig rig = new Rig()) {
            rig.engine.start();
            rig.submit = id -> {};
            rig.await = () -> {
                // Other threads sampled uptime on schedule while this alarm was delayed.
                rig.advanceComparisons(DEADLINE + 5000);
                rig.timers.next().run();
            };
            Output result = rig.request();
            check(result.terminal == 1 && !result.success && rig.stops == 1 && rig.counter("deadline") == 1,
                    "delayed timer missed its terminal");
        }
    }

    private static void clockGaps() {
        for (boolean firstEventCompletes : new boolean[] {false, true}) {
            try (Rig rig = new Rig()) {
                rig.engine.start();
                rig.submit = id -> rig.events.begin(id, PCM);
                rig.await = () -> {
                    rig.advanceComparisons(5000);
                    rig.now = 35000;
                    if (firstEventCompletes) {
                        rig.events.finished(rig.ids.get(0), true);
                    } else {
                        rig.timers.next().run();
                        check(rig.counter("lastDeadlineAtMillis") == 50000, "chunk deadline did not move by 29 s");
                        rig.await = () -> {
                            rig.advanceComparisons(49999);
                            rig.timers.next().run();
                            check(rig.counter("deadline") == 0, "extended deadline ended one millisecond early");
                            rig.now++;
                            rig.timers.next().run();
                        };
                    }
                };
                Output output = rig.request("x".repeat(98), 100, false);
                check(rig.counter("pausedMillis") == 29000 && output.success == firstEventCompletes,
                        "wrong gap compensation for the chunk");
                check(output.terminal == 1 && rig.counter("deadline") == (firstEventCompletes ? 0 : 1),
                        "gap moved the terminal incorrectly");
            }
        }
        try (Rig rig = new Rig()) {
            rig.initResult = null;
            rig.engine.start();
            rig.now = 1999;
            rig.timers.next().run();
            check(rig.timers.next().millis == 1 && rig.counter("ready") == 0,
                    "early init alarm did not rearm for the final millisecond");
            rig.now = 2000;
            rig.init.accept(true);
            check(rig.counter("ready") == 0, "init success at exactly the deadline was accepted");
        }
        try (Rig rig = new Rig()) {
            rig.initResult = null;
            rig.engine.start();
            rig.advanceComparisons(500);
            rig.now = 30500;
            rig.init.accept(true);
            check(rig.counter("pausedMillis") == 29000 && rig.counter("ready") == 1,
                    "init success with time remaining after a stall was rejected");
        }
    }

    private static void rateAndEmptyFormat() {
        try (Rig rig = new Rig()) {
            rig.engine.start();
            check(rig.request("x".repeat(30), 5, false).success && rig.rates.equals(List.of(5)),
                    "chunk budget changed the caller's rate");
            check(rig.counter("lastDeadlineMillis") == 64286, "unclamped rate reached the chunk budget");
            rig.submit = id -> rig.events.finished(id, true);
            Output output = rig.request("x".repeat(350), 100, false);
            check(output.terminal == 1 && !output.success && rig.ids.size() == 2,
                    "completion without a format queued another chunk");
        }
    }

    private static void byteLimitAndDump() {
        try (Rig rig = new Rig()) {
            rig.engine.start();
            rig.submit = id -> {
                rig.events.begin(id, PCM);
                for (long i = 0; i < SpeechChunks.BYTE_LIMIT; i += 8192) {
                    rig.events.audio(id, new byte[8192]);
                }
                rig.events.finished(id, true);
            };
            Output output = rig.request();
            check(!output.success && output.terminal == 1 && rig.stops == 1, "byte limit");
            check(rig.counter("byteLimit") == 1 && rig.counter("maxChunkBytes") == 4_186_112,
                    "byte counters");
            check(!rig.request(SAMPLE, 100, true).success && rig.counter("nested") == 1,
                    "nested request counter");
        }
    }

    private static void voices(Path fixture) throws Exception {
        List<String> expected = Files.readAllLines(fixture).stream().filter(s -> !s.startsWith("#")).toList();
        List<String> actual = SpeechVoices.LOCALES.stream().map(Locale::toLanguageTag).sorted().toList();
        check(actual.equals(expected), "voice locale table");
        check(SpeechVoices.byName("en-US-x-espeak").equals(Locale.US), "name lookup");
        check(SpeechVoices.availability("eng", "USA", "") == 2, "exact country availability");
        check(SpeechVoices.availability("eng", "GBR", "scotland") == 2, "variant availability");
        check(SpeechVoices.match("zho", "HKG", "").equals(Locale.forLanguageTag("zh-HK")), "Cantonese");
        check(SpeechVoices.availability("xxx", "", "") == -2, "unknown language");

        var languages = new HashSet<String>();
        for (String line : Files.readAllLines(fixture.resolveSibling("espeak-default-voices.txt"))) {
            if (line.startsWith("#")) {
                continue;
            }
            String[] fields = line.split(" ");
            String country = fields[1].equals("-") ? "" : fields[1];
            Locale query = Locale.forLanguageTag(fields[0]);
            if (country.isEmpty()) {
                languages.add(query.getLanguage());
            }
            Locale chosen = SpeechVoices.match(query.getISO3Language().toUpperCase(Locale.ROOT),
                    country.toLowerCase(Locale.ROOT), "");
            check(chosen != null && chosen.toLanguageTag().equals(fields[2]), "default selection for " + line);
        }
        check(languages.equals(new HashSet<>(SpeechVoices.LOCALES.stream().map(Locale::getLanguage).toList())),
                "default voice fixture misses a table language");
    }

    public static void main(String[] args) throws Exception {
        speechChunks();
        markup();
        deadlineAndStaleId();
        lostAndCancelled();
        unavailable();
        queuedWorker();
        discardOlderPcm();
        deadlineEvents();
        clockGaps();
        rateAndEmptyFormat();
        byteLimitAndDump();
        voices(Path.of(args[0]));
        hostRouting();
        partialUtterances();
        SpeechServiceTest.run();
        System.out.println("PASS speech engine: deadlines, gaps, markup, bounded queue, voices and counters");
    }
}
