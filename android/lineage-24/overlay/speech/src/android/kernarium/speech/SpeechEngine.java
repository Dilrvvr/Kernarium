// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import java.io.PrintWriter;
import java.util.ArrayDeque;
import java.util.List;
import java.util.Locale;
import java.util.function.Function;
import java.util.concurrent.Executor;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;
import java.util.function.Supplier;

final class SpeechEngine {
    record Format(int sampleRate, int encoding, int channels) {}
    record Request(CharSequence text, Locale locale, Locale localLocale, int rate, int pitch, boolean nested) {
        Request(CharSequence text, Locale locale, int rate, int pitch, boolean nested) {
            this(text, locale, locale, rate, pitch, nested);
        }

        Request forInner() {
            return new Request(text, localLocale, rate, pitch, nested);
        }
    }
    record HostTicket(SpeechSession session, SpeechSession.Chunk chunk) {}

    interface Host {
        boolean paired();
        boolean serves(Locale locale);
        HostTicket submit(Object owner, Locale locale, String text, int rate, int pitch);
        void stop(Object owner, boolean finish);
    }

    private record HostRouting(Host host, Function<String, Locale> pickerName, Supplier<Locale> systemLocale) {}

    interface Clock {
        long millis();
        // Called with the engine monitor held. A fake may advance time instead of waiting.
        void await(Object monitor, long millis) throws InterruptedException;
    }

    interface ClientFactory {
        Client connect(Consumer<Boolean> initialized, Events events);
    }

    interface Client {
        boolean submit(CharSequence text, Locale locale, int rate, int pitch, String id,
                BooleanSupplier submitted);
        boolean stop();
        void shutdown();
        // Read by the client worker, for the identity counters.
        String engine();
    }

    interface Events {
        void begin(String id, Format format);
        void audio(String id, byte[] pcm);
        void finished(String id, boolean success);
        default void range(String id, int start, int end, int frames) {}
    }

    interface Output {
        boolean start(Format format);
        boolean audio(byte[] pcm, BooleanSupplier cancelled);
        boolean stopped();
        Outcome finished(boolean success);
        default void range(int frames, int start, int end) {}
    }

    enum Outcome { COMPLETED, FAILED, CANCELLED }

    static final String ESPEAK = "com.reecedunn.espeak";
    private static final long INIT_MILLIS = 2000;
    private static final long RETRY_MILLIS = 10_000;
    private static final long CHECK_MILLIS = 1000;

    private enum Connection { CONNECTING, READY, SUSPECT, UNUSABLE, CLOSED }
    private enum End { SUCCESS, INNER_ERROR, PACKAGE_CHANGE, DEADLINE, CLIENT_REPORT, LIMIT, CANCEL }

    private final ClientFactory factory;
    private final Executor worker;
    private final ScheduledExecutorService timers;
    private final Clock clock;
    private volatile HostRouting hostRouting;

    // The worker owns the framework client and is the only thread that calls it.
    // Never hold this monitor over Binder, an output callback, or shutdown.
    private Client client;
    private long clientGeneration;
    private Connection connection = Connection.SUSPECT;
    private long generation;
    private long initDeadline;
    private ScheduledFuture<?> initTimer;
    private long retryAt;
    private long lastComparison = -1;
    private long pausedMillis;
    private Run run;
    private boolean draining;
    private Runnable control;
    private Stop pendingStop;
    private Submission pendingSend;

    private record Stop(long generation, boolean observeError) {}
    private record Submission(Chunk chunk, CharSequence text, Locale locale, int rate, int pitch,
            long bound) {}
    private long requests;
    private long nested;
    private long completed;
    private long failed;
    private long cancelled;
    private long chunks;
    private long maxChunkBytes;
    private long lastDeadlineMillis;
    private long lastDeadlineAtMillis;
    private long lastSubmissionMillis;
    private long rebuilds;
    private long nextId;
    private int engineIdentity; // 0 none, 1 eSpeak NG, 2 any other package
    private final long[] endings = new long[End.values().length];

    private static final class Run {
        final Object request;
        final Object hostToken = new Object();
        boolean cancelled;
        boolean failed;
        Chunk chunk;
        Chunk draining;

        Run(Object request) {
            this.request = request;
        }
    }

    void attachHost(Host host, Function<String, Locale> pickerName, Supplier<Locale> systemLocale) {
        hostRouting = new HostRouting(host, pickerName, systemLocale);
    }

    private static final class Chunk {
        final String id;
        final long generation;
        final ArrayDeque<byte[]> pcm = new ArrayDeque<>();
        final ArrayDeque<SpeechWire.Range> ranges = new ArrayDeque<>();
        final int textUnits;
        final int textOffset;
        long deadline;
        long bytes;
        Format format;
        boolean queued;
        End end;
        ScheduledFuture<?> timer;

        Chunk(String id, long generation, long deadline, int textUnits, int textOffset) {
            this.id = id;
            this.generation = generation;
            this.deadline = deadline;
            this.textUnits = textUnits;
            this.textOffset = textOffset;
        }
    }

    SpeechEngine(ClientFactory factory, Executor worker, ScheduledExecutorService timers,
            Clock clock) {
        this.factory = factory;
        this.worker = worker;
        this.timers = timers;
        this.clock = clock;
    }

    synchronized void start() {
        connect();
    }

    synchronized void packageChanged(boolean enabled, boolean replaced) {
        if (connection == Connection.CLOSED) {
            return;
        }
        long now = comparisonTime();
        if (run != null && run.chunk != null) {
            deadlineReached(run.chunk, now);
        }
        if (!enabled) {
            endActiveChunkForPackageChange();
            cancelInitTimer();
            ++generation;
            connection = Connection.UNUSABLE;
            retryAt = now + RETRY_MILLIS;
            engineIdentity = 0;
            control = this::disconnect;
            scheduleWorker();
            notifyAll();
        } else if (replaced || (connection != Connection.CONNECTING && connection != Connection.READY)) {
            endActiveChunkForPackageChange();
            connect();
        }
    }

    private void endActiveChunkForPackageChange() {
        if (run != null && run.chunk != null) {
            end(run.chunk, End.PACKAGE_CHANGE);
        }
    }

    private void connect() {
        cancelInitTimer();
        long epoch = ++generation;
        if (epoch > 1) {
            ++rebuilds;
        }
        long now = comparisonTime();
        lastComparison = now;
        initDeadline = now + INIT_MILLIS;
        connection = Connection.CONNECTING;
        armInitTimer(epoch, now);
        control = () -> open(epoch);
        scheduleWorker();
        notifyAll();
    }

    // A long gap between checks can also come from a host stall that advanced guest uptime.
    // Only the pending budgets move. Submission timestamps remain on the uptime clock.
    private long comparisonTime() {
        long now = clock.millis();
        Chunk pending = run == null ? null : run.chunk;
        boolean initPending = connection == Connection.CONNECTING;
        boolean chunkPending = pending != null && pending.end == null;
        if (!initPending && !chunkPending) {
            lastComparison = -1;
            return now;
        }
        long gap = now - lastComparison;
        if (lastComparison >= 0 && gap > 2 * CHECK_MILLIS) {
            long pause = gap - CHECK_MILLIS;
            pausedMillis += pause;
            if (initPending) {
                initDeadline += pause;
            }
            if (chunkPending) {
                pending.deadline += pause;
                lastDeadlineAtMillis = pending.deadline;
            }
        }
        lastComparison = now;
        return now;
    }

    private void armInitTimer(long epoch, long now) {
        initTimer = timers.schedule(() -> checkInit(epoch), Math.min(CHECK_MILLIS, initDeadline - now),
                TimeUnit.MILLISECONDS);
    }

    private synchronized void checkInit(long epoch) {
        if (generation == epoch && connection == Connection.CONNECTING) {
            long now = comparisonTime();
            if (now < initDeadline) {
                armInitTimer(epoch, now);
            } else {
                finishInit(epoch, false, now);
            }
        }
    }

    private void cancelInitTimer() {
        if (initTimer != null) {
            initTimer.cancel(false);
            initTimer = null;
        }
    }

    private void open(long epoch) {
        synchronized (this) {
            if (epoch != generation || connection != Connection.CONNECTING) {
                return;
            }
        }
        try {
            disconnect();
            client = factory.connect(success -> initialized(epoch, success), new ClientEvents());
            clientGeneration = epoch;
            updateIdentity(epoch);
        } catch (RuntimeException ignored) {
            initialized(epoch, false);
        }
    }

    private void disconnect() {
        Client previous = client;
        client = null;
        if (previous != null) {
            try {
                previous.shutdown();
            } catch (RuntimeException ignored) {
                // The session may already be gone.
            }
        }
    }

    private void updateIdentity(long epoch) {
        String name = client == null ? null : client.engine();
        synchronized (this) {
            if (generation == epoch && (connection == Connection.READY || connection == Connection.CONNECTING)) {
                engineIdentity = name == null ? 0 : ESPEAK.equals(name) ? 1 : 2;
            }
        }
    }

    private synchronized void initialized(long epoch, boolean success) {
        if (generation != epoch || connection != Connection.CONNECTING) {
            return;
        }
        long now = comparisonTime();
        finishInit(epoch, success && now < initDeadline, now);
    }

    private void finishInit(long epoch, boolean success, long now) {
        cancelInitTimer();
        if (success) {
            connection = Connection.READY;
        } else if (epoch == 1) {
            connection = Connection.SUSPECT;
        } else {
            connection = Connection.UNUSABLE;
            retryAt = now + RETRY_MILLIS;
        }
        if (connection != Connection.READY) {
            engineIdentity = 0;
            control = this::disconnect;
            scheduleWorker();
        }
        notifyAll();
    }

    private boolean ready(Run active) throws InterruptedException {
        synchronized (this) {
            if (connection == Connection.SUSPECT
                    || (connection == Connection.UNUSABLE && clock.millis() >= retryAt)) {
                connect();
            }
            while (!active.cancelled && connection == Connection.CONNECTING) {
                long now = comparisonTime();
                long remaining = initDeadline - now;
                if (remaining <= 0) {
                    finishInit(generation, false, now);
                    break;
                }
                clock.await(this, Math.min(CHECK_MILLIS, remaining));
            }
            return !active.cancelled && connection == Connection.READY;
        }
    }

    void synthesize(Object identity, Request request, Output output) {
        Run active = new Run(identity);
        synchronized (this) {
            ++requests;
            if (request.nested()) {
                ++nested;
            }
            run = active;
        }
        if (output.stopped()) {
            stop(identity);
        }
        boolean success = false;
        try {
            if (!request.nested()) {
                success = render(active, request, new Sink(active, output));
            }
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
        } finally {
            finish(active, output, success);
        }
    }

    private void finish(Run active, Output output, boolean success) {
        boolean wasCancelled;
        synchronized (this) {
            if (active.chunk != null && end(active.chunk, End.CANCEL)) {
                stopInner(active.chunk.generation, true);
            }
            run = null;
            wasCancelled = active.cancelled;
        }
        HostRouting route = hostRouting;
        if (route != null) {
            route.host().stop(active.hostToken, true);
        }
        // The framework callback serializes finishing against its own stop. The stop hook can
        // still be queued on the Binder thread after the active request is cleared.
        Outcome outcome = wasCancelled ? Outcome.CANCELLED : output.finished(success);
        synchronized (this) {
            switch (outcome) {
                case CANCELLED -> ++cancelled;
                case COMPLETED -> ++completed;
                case FAILED -> ++failed;
            }
        }
    }

    private final class Sink {
        private final Run active;
        private final Output output;
        private Format format;
        private long frames;

        Sink(Run active, Output output) {
            this.active = active;
            this.output = output;
        }

        boolean start(Format reported) {
            if (reported == null || aborted(active)) {
                return false;
            }
            if (format != null) {
                return format.equals(reported);
            }
            if (!output.start(reported)) {
                return false;
            }
            format = reported;
            return true;
        }

        boolean audio(byte[] pcm) {
            if (aborted(active) || output.stopped() || !output.audio(pcm, () -> aborted(active) || output.stopped())) {
                return false;
            }
            int width = format.encoding() == 2 ? 2 : format.encoding() == 4 ? 4 : 1;
            frames += pcm.length / (width * format.channels());
            return true;
        }

        void range(long at, int start, int end) {
            if (at <= Integer.MAX_VALUE && start < end && !aborted(active) && !output.stopped()) {
                output.range((int) at, start, end);
            }
        }
    }

    private boolean render(Run active, Request request, Sink sink) throws InterruptedException {
        HostRouting route = hostRouting;
        if (route == null || !route.host().paired() || !SpeechText.canRouteToHost(request.text())) {
            return renderInner(active, request.forInner(), sink, -1);
        }
        Locale system = route.systemLocale().get();
        var runs = SpeechAndroidText.runs(request.text(), request.locale(), system, route.pickerName());
        for (var run : runs) {
            if (aborted(active) || sink.output.stopped()) {
                return false;
            }
            CharSequence text = request.text().subSequence(run.start(), run.end());
            Locale hostLocale = SpeechLanguages.hostLocale(run.locale(), system);
            boolean success;
            if (route.host().serves(hostLocale)) {
                success = renderHost(active, request, route.host(), text, run.start(), hostLocale, run.locale(), system, sink);
            } else {
                success = renderWithoutHost(active, request, route.host(), text, run.start(), run.locale(), system, sink);
            }
            if (!success) {
                return false;
            }
        }
        return sink.format != null;
    }

    private boolean renderHost(Run active, Request request, Host host, CharSequence text, int sourceStart,
            Locale voice, Locale language, Locale system, Sink sink) throws InterruptedException {
        var prepared = SpeechAndroidText.prepare(text);
        var pieces = new SpeechChunks(prepared.text(), voice, budgetRate(request.rate()));
        int end = 0;
        while (pieces.hasNext()) {
            int start = end;
            int from = prepared.fallbackOffset(start);
            end += pieces.next().length();
            while (start < end) {
                if (aborted(active) || sink.output.stopped()) {
                    return false;
                }
                HostTicket ticket = submitHost(active, host, voice, prepared.text().substring(start, end), request);
                if (ticket != null) {
                    var result = drainHost(active, sink, ticket, prepared, sourceStart, start);
                    if (result == null) {
                        return false;
                    }
                    int prior = start;
                    if (result.resume() > 0) {
                        start = SpeechChunks.plainStart(prepared.text(), start + result.resume());
                        if (start > prior) {
                            // A spoken checkpoint belongs to the word, even across a later host retry.
                            from = prepared.sourceOffset(start);
                        }
                    }
                    if (result.end() == SpeechSession.End.COMPLETE) {
                        break;
                    }
                    if (result.end() == SpeechSession.End.TRUNCATED && start > prior) {
                        continue;
                    }
                }
                from = SpeechChunks.plainStart(text.toString(), from);
                int to = prepared.fallbackOffset(end);
                int offset = sourceStart < 0 ? -1 : sourceStart + from;
                if (!renderFallback(active, request, text.subSequence(from, to), offset, language, system, sink)) {
                    return false;
                }
                break;
            }
        }
        return sink.format != null && !aborted(active);
    }

    private synchronized HostTicket submitHost(Run active, Host host, Locale voice, String text, Request request) {
        return aborted(active) ? null : host.submit(active.hostToken, voice, text, request.rate(), request.pitch());
    }

    private SpeechSession.Result drainHost(Run active, Sink sink, HostTicket ticket, SpeechText.Prepared prepared,
            int sourceStart, int textOffset) throws InterruptedException {
        var session = ticket.session();
        var chunk = ticket.chunk();
        long frameBase = sink.frames;
        var format = new Format(SpeechWire.SAMPLE_RATE, 2, 1);
        boolean drained = false;
        try {
            SpeechSession.Output block;
            while (!aborted(active) && !sink.output.stopped() && (block = session.take(chunk)) != null) {
                byte[] pcm = block.pcm();
                boolean accepted = false;
                try {
                    if (!sink.start(format)) {
                        return null;
                    }
                    if (sourceStart >= 0) {
                        for (var range : block.ranges()) {
                            int start = prepared.sourceOffset(textOffset + (int) range.start());
                            int end = prepared.sourceOffset(textOffset + (int) range.end());
                            sink.range(frameBase + range.sample(), sourceStart + start, sourceStart + end);
                        }
                    }
                    accepted = pcm == null || sink.audio(pcm);
                    if (!accepted) {
                        return null;
                    }
                } finally {
                    if (pcm != null) {
                        session.consumed(chunk, pcm.length, accepted);
                    }
                }
            }
            if (aborted(active) || sink.output.stopped()) {
                return null;
            }
            drained = true;
            return session.result(chunk);
        } finally {
            if (!drained) {
                session.discardOutput(chunk);
            }
        }
    }

    private static Locale innerVoice(Locale language) {
        Locale inner = SpeechLanguages.innerLocale(language);
        return SpeechVoices.match(inner.getLanguage(), inner.getCountry(), inner.getVariant());
    }

    private boolean renderWithoutHost(Run active, Request request, Host host, CharSequence text, int offset,
            Locale language, Locale system, Sink sink) throws InterruptedException {
        if (innerVoice(language) == null) {
            Locale nearest = SpeechLanguages.nearest(language);
            if (nearest != null && host.serves(nearest)) {
                return renderHost(active, request, host, text, offset, nearest, language, system, sink);
            }
            if (nearest == null || innerVoice(nearest) == null) {
                var standIn = SpeechLanguages.standIn(text.toString(), language, system);
                Locale voice = SpeechLanguages.hostLocale(standIn.locale(), system);
                if (host.serves(voice)) {
                    return renderHost(active, request, host, standIn.text(), -1, voice, standIn.locale(), system, sink);
                }
            }
        }
        return renderFallback(active, request, text, offset, language, system, sink);
    }

    private boolean renderFallback(Run active, Request request, CharSequence text, int offset, Locale language,
            Locale system, Sink sink) throws InterruptedException {
        Locale voice = innerVoice(language);
        if (voice == null) {
            Locale nearest = SpeechLanguages.nearest(language);
            if (nearest != null) {
                voice = innerVoice(nearest);
            }
        }
        if (voice == null) {
            var standIn = SpeechLanguages.standIn(text.toString(), language, system);
            text = standIn.text();
            offset = -1;
            voice = innerVoice(standIn.locale());
            if (voice == null) {
                voice = SpeechVoices.DEFAULT;
            }
        }
        return renderInner(active, new Request(text, voice, request.rate(), request.pitch(), false), sink, offset);
    }

    private boolean renderInner(Run active, Request request, Sink sink, int sourceOffset) throws InterruptedException {
        if (aborted(active) || !ready(active)) {
            return false;
        }
        SpeechChunks text = new SpeechChunks(request.text(), request.locale(), budgetRate(request.rate()));
        Chunk chunk = submit(active, request, text.hasNext() ? text.next() : request.text(), sourceOffset);
        while (chunk != null) {
            Chunk next = null;
            long frameBase = sink.frames;
            while (true) {
                byte[] pcm;
                Format reported;
                List<SpeechWire.Range> ranges;
                synchronized (this) {
                    active.draining = chunk;
                    while (!aborted(active) && chunk.end == null && chunk.pcm.isEmpty() && chunk.ranges.isEmpty()
                            && (sink.format != null || chunk.format == null)) {
                        long now = comparisonTime();
                        if (!deadlineReached(chunk, now)) {
                            clock.await(this, Math.min(CHECK_MILLIS, chunk.deadline - now));
                        }
                    }
                    if (aborted(active)) {
                        return false;
                    }
                    if (chunk.end == End.SUCCESS && next == null && text.hasNext()) {
                        // Pipeline one chunk ahead while delivering the previous chunk's tail.
                        int nextOffset = chunk.textOffset < 0 ? -1 : chunk.textOffset + chunk.textUnits;
                        next = submit(active, request, text.next(), nextOffset);
                        if (next == null) {
                            return false;
                        }
                    }
                    pcm = chunk.pcm.poll();
                    reported = chunk.format;
                    ranges = List.copyOf(chunk.ranges);
                    chunk.ranges.clear();
                    if (pcm == null && ranges.isEmpty() && chunk.end == End.SUCCESS) {
                        break;
                    }
                }
                if (!sink.start(reported)) {
                    return false;
                }
                for (var range : ranges) {
                    sink.range(frameBase + range.sample(), chunk.textOffset + (int) range.start(),
                            chunk.textOffset + (int) range.end());
                }
                if (pcm != null && !sink.audio(pcm)) {
                    return false;
                }
            }
            if (!sink.start(chunk.format)) {
                return false;
            }
            chunk = next;
        }
        return sink.format != null && !aborted(active);
    }

    private synchronized boolean aborted(Run active) {
        if (active.cancelled || active.failed) {
            return true;
        }
        Chunk pending = active.chunk;
        return pending != null && pending.end == null && deadlineReached(pending, comparisonTime());
    }

    private static int budgetRate(int callerRate) {
        return Math.max(10, callerRate);
    }

    private synchronized Chunk submit(Run active, Request request, CharSequence text, int textOffset) {
        if (aborted(active) || connection != Connection.READY) {
            return null;
        }
        long bound = SpeechChunks.deadlineMillis(text.length(), budgetRate(request.rate()));
        long now = comparisonTime();
        lastComparison = now;
        Chunk chunk = new Chunk(Long.toString(++nextId), generation, now + bound, text.length(), textOffset);
        active.chunk = chunk;
        ++chunks;
        lastDeadlineMillis = bound;
        lastDeadlineAtMillis = chunk.deadline;
        lastSubmissionMillis = now;
        // An output callback may block on Android playback. The timer still stops the job.
        armChunkTimer(chunk, now);
        // Own the text in this one removable slot. It is never captured by the executor.
        pendingSend = new Submission(chunk, text, request.locale(), request.rate(),
                request.pitch(), bound);
        scheduleWorker();
        return chunk;
    }

    private void scheduleWorker() {
        if (!draining) {
            draining = true;
            worker.execute(this::drainWorker);
        }
    }

    private void drainWorker() {
        while (true) {
            Runnable nextControl = null;
            Stop stop = null;
            Submission send = null;
            synchronized (this) {
                if (pendingStop != null) {
                    stop = pendingStop;
                    pendingStop = null;
                } else if (control != null) {
                    nextControl = control;
                    control = null;
                } else if (pendingSend != null) {
                    send = pendingSend;
                    pendingSend = null;
                } else {
                    draining = false;
                    return;
                }
            }
            if (nextControl != null) {
                nextControl.run();
            } else if (stop != null) {
                performStop(stop);
            } else {
                send(send);
            }
        }
    }

    private void send(Submission submission) {
        Chunk chunk = submission.chunk();
        synchronized (this) {
            if (chunk.end != null || deadlineReached(chunk, comparisonTime())) {
                return;
            }
            if (connection != Connection.READY || generation != chunk.generation) {
                end(chunk, End.INNER_ERROR);
                return;
            }
        }
        boolean accepted = false;
        try {
            accepted = client != null && client.submit(submission.text(), submission.locale(),
                    submission.rate(), submission.pitch(), chunk.id,
                    () -> submitted(chunk, submission.bound()));
        } catch (RuntimeException ignored) {
            // Binder setup can fail while the package is being replaced.
        }
        updateIdentity(chunk.generation);
        synchronized (this) {
            if (chunk.end != null || deadlineReached(chunk, comparisonTime())) {
                return;
            }
            if (accepted) {
                chunk.queued = true;
            } else {
                end(chunk, End.INNER_ERROR);
            }
        }
    }

    private synchronized boolean submitted(Chunk chunk, long bound) {
        long now = comparisonTime();
        if (chunk.end != null || deadlineReached(chunk, now)) {
            return false;
        }
        lastSubmissionMillis = now;
        chunk.deadline = lastSubmissionMillis + bound;
        lastDeadlineAtMillis = chunk.deadline;
        return true;
    }

    private void armChunkTimer(Chunk chunk, long now) {
        chunk.timer = timers.schedule(() -> expire(chunk), Math.min(CHECK_MILLIS, chunk.deadline - now),
                TimeUnit.MILLISECONDS);
    }

    private synchronized void expire(Chunk chunk) {
        if (chunk.end != null) {
            return;
        }
        long now = comparisonTime();
        if (!deadlineReached(chunk, now)) {
            armChunkTimer(chunk, now);
        }
    }

    private boolean deadlineReached(Chunk chunk, long now) {
        if (now >= chunk.deadline && end(chunk, End.DEADLINE)) {
            stopInner(chunk.generation, false);
            return true;
        }
        return false;
    }

    private boolean end(Chunk chunk, End reason) {
        if (chunk.end != null) {
            return false;
        }
        chunk.end = reason;
        if (pendingSend != null && pendingSend.chunk() == chunk) {
            pendingSend = null;
        }
        chunk.timer.cancel(false);
        ++endings[reason.ordinal()];
        if (reason != End.SUCCESS) {
            chunk.pcm.clear();
            chunk.ranges.clear();
            if (run != null && run.chunk == chunk) {
                run.failed = true;
                if (run.draining != null) {
                    run.draining.pcm.clear();
                    run.draining.ranges.clear();
                }
            }
        }
        if ((reason == End.INNER_ERROR || reason == End.DEADLINE || reason == End.CLIENT_REPORT)
                && connection == Connection.READY && generation == chunk.generation) {
            connection = Connection.SUSPECT;
        }
        notifyAll();
        return true;
    }

    private void stopInner(long epoch, boolean observeError) {
        // One stop flushes all queued work for this client. A newer client is
        // protected by its generation, and replacing the old one shuts it down.
        if (pendingStop == null || pendingStop.generation() != epoch || observeError) {
            pendingStop = new Stop(epoch, observeError);
        }
        scheduleWorker();
    }

    private void performStop(Stop stop) {
        if (client == null || clientGeneration != stop.generation()) {
            return;
        }
        boolean stopped = false;
        try {
            stopped = client.stop();
        } catch (RuntimeException ignored) {
            // The client may already have disconnected.
        }
        synchronized (this) {
            if (!stopped && stop.observeError() && generation == stop.generation()
                    && connection == Connection.READY) {
                ++endings[End.INNER_ERROR.ordinal()];
                connection = Connection.SUSPECT;
            }
        }
    }

    synchronized void stop(Object request) {
        if (run != null && run.request == request && !run.cancelled) {
            run.cancelled = true;
            if (run.chunk != null && end(run.chunk, End.CANCEL)) {
                stopInner(run.chunk.generation, true);
            }
            HostRouting route = hostRouting;
            if (route != null) {
                route.host().stop(run.hostToken, false);
            }
            notifyAll();
        }
    }

    synchronized void close() {
        if (run != null) {
            stop(run.request);
        }
        cancelInitTimer();
        connection = Connection.CLOSED;
        ++generation;
        control = this::disconnect;
        scheduleWorker();
    }

    private final class ClientEvents implements Events {
        private Chunk current(String id) {
            Chunk chunk = run == null ? null : run.chunk;
            if (chunk == null || chunk.end != null || !chunk.id.equals(id)
                    || deadlineReached(chunk, comparisonTime())) {
                return null;
            }
            return chunk;
        }

        @Override
        public void begin(String id, Format format) {
            synchronized (SpeechEngine.this) {
                Chunk chunk = current(id);
                if (chunk != null) {
                    chunk.format = format;
                    SpeechEngine.this.notifyAll();
                }
            }
        }

        @Override
        public void audio(String id, byte[] pcm) {
            synchronized (SpeechEngine.this) {
                Chunk chunk = current(id);
                if (chunk == null || pcm.length == 0) {
                    return;
                }
                if (pcm.length >= SpeechChunks.BYTE_LIMIT - chunk.bytes) {
                    end(chunk, End.LIMIT);
                    stopInner(chunk.generation, true);
                    return;
                }
                chunk.bytes += pcm.length;
                maxChunkBytes = Math.max(maxChunkBytes, chunk.bytes);
                chunk.pcm.add(pcm);
                SpeechEngine.this.notifyAll();
            }
        }

        @Override
        public void range(String id, int start, int end, int frames) {
            synchronized (SpeechEngine.this) {
                Chunk chunk = current(id);
                if (chunk != null && chunk.textOffset >= 0 && start >= 0 && start < end && end <= chunk.textUnits
                        && frames >= 0 && chunk.ranges.size() < chunk.textUnits) {
                    chunk.ranges.add(new SpeechWire.Range(start, end, frames));
                    SpeechEngine.this.notifyAll();
                }
            }
        }

        @Override
        public void finished(String id, boolean success) {
            synchronized (SpeechEngine.this) {
                Chunk chunk = current(id);
                if (chunk != null) {
                    end(chunk, success && chunk.format != null ? End.SUCCESS : End.CLIENT_REPORT);
                }
            }
        }
    }

    synchronized void dump(PrintWriter writer) {
        long now = comparisonTime();
        writer.printf("requests=%d nested=%d completed=%d failed=%d cancelled=%d chunks=%d%n",
                requests, nested, completed, failed, cancelled, chunks);
        writer.printf("pending=%d maxChunkBytes=%d lastDeadlineMillis=%d lastSubmissionMillis=%d%n",
                run != null && run.chunk != null && run.chunk.queued && run.chunk.end == null ? 1 : 0,
                maxChunkBytes, lastDeadlineMillis, lastSubmissionMillis);
        writer.printf("nowMillis=%d pausedMillis=%d lastDeadlineAtMillis=%d%n", now, pausedMillis,
                lastDeadlineAtMillis);
        writer.printf("rebuilds=%d engineIdentity=%d ready=%d innerError=%d packageChange=%d deadline=%d "
                        + "clientReport=%d byteLimit=%d%n",
                rebuilds, engineIdentity, connection == Connection.READY ? 1 : 0, endings[End.INNER_ERROR.ordinal()],
                endings[End.PACKAGE_CHANGE.ordinal()], endings[End.DEADLINE.ordinal()],
                endings[End.CLIENT_REPORT.ordinal()], endings[End.LIMIT.ordinal()]);
    }
}
