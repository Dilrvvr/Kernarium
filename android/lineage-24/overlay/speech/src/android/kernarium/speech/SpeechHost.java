// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.MessageQueue;
import android.system.ErrnoException;
import java.io.IOException;
import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.BooleanSupplier;
import java.util.function.Supplier;

import static android.os.MessageQueue.OnFileDescriptorEventListener.EVENT_ERROR;
import static android.os.MessageQueue.OnFileDescriptorEventListener.EVENT_INPUT;
import static android.os.MessageQueue.OnFileDescriptorEventListener.EVENT_OUTPUT;

/** Owns the relay descriptor on a single looper. Framework callers only queue work. */
final class SpeechHost implements SpeechEngine.Host {
    private final SpeechEngine.Clock clock;
    private final BooleanSupplier touchExploration;
    private final Supplier<Locale> systemLocale;
    private final SpeechSession.Counts counts = new SpeechSession.Counts();
    private final AtomicBoolean workPosted = new AtomicBoolean();
    private final HandlerThread reader;
    private final Runnable work = this::run;
    private final Runnable timer = this::run;
    private final Runnable reconnect = this::connect;
    private volatile Handler handler;
    private volatile Link current;
    private volatile boolean closed;
    private long retryMillis = 1000;

    private final class Link {
        final SpeechSocket socket;
        final SpeechSession state;
        final SpeechWire.FrameInput input = new SpeechWire.FrameInput();
        final ByteBuffer buffer = ByteBuffer.allocate(SpeechWire.MAX_FRAME);
        final MessageQueue.OnFileDescriptorEventListener ready;
        long partialSince = -1;
        long writeSince = -1;
        long comparedAt = -1;

        Link(SpeechSocket socket) {
            this.socket = socket;
            state = new SpeechSession(clock, SpeechHost.this::wake, touchExploration, systemLocale,
                    counts, SpeechSession.DELIVERY_GAP_MILLIS);
            ready = (fd, events) -> ready(this, events);
        }

        long now() {
            long now = clock.millis();
            long gap = comparedAt < 0 ? 0 : now - comparedAt;
            if (gap > 2000) {
                if (partialSince >= 0) {
                    partialSince += gap;
                }
                if (writeSince >= 0) {
                    writeSince += gap;
                }
            }
            comparedAt = now;
            return now;
        }
    }

    SpeechHost(SpeechEngine.Clock clock, BooleanSupplier readerEnabled, Supplier<Locale> systemLocale) {
        this.clock = clock;
        this.touchExploration = readerEnabled;
        this.systemLocale = systemLocale;
        reader = new HandlerThread("speech-relay") {
            @Override protected void onLooperPrepared() {
                handler = new Handler(Looper.myLooper());
                connect();
            }
        };
        reader.start();
    }

    List<Locale> voices() {
        Link link = current;
        return link == null ? List.of() : link.state.voices();
    }

    @Override public boolean paired() {
        Link link = current;
        return link != null && link.state.paired();
    }

    @Override public boolean serves(Locale locale) {
        Link link = current;
        return link != null && link.state.serves(locale);
    }

    @Override public SpeechEngine.HostTicket submit(Object owner, Locale locale, String text, int rate, int pitch) {
        Link link = current;
        if (link == null) {
            return null;
        }
        var chunk = link.state.submit(owner, locale, text, rate, pitch);
        return chunk == null ? null : new SpeechEngine.HostTicket(link.state, chunk);
    }

    @Override public void stop(Object owner, boolean finish) {
        Link link = current;
        if (link != null) {
            link.state.stop(owner, finish);
        }
    }

    void touchChanged() {
        Link link = current;
        if (link != null) {
            link.state.touchChanged();
        }
    }

    void prewarm(Locale locale) {
        Link link = current;
        if (link != null) {
            link.state.prewarm(locale);
        }
    }

    void dump(PrintWriter out) {
        counts.dump(out);
        out.printf(Locale.ROOT, "hostAvailable=%d%n", serves(Locale.US) ? 1 : 0);
    }

    void close() {
        closed = true;
        Link link = current;
        if (link != null) {
            link.state.close("shutdown");
        }
        wake();
    }

    private void wake() {
        Handler target = handler;
        if (target != null && workPosted.compareAndSet(false, true)) {
            target.post(work);
        }
    }

    private void connect() {
        if (closed) {
            reader.quitSafely();
            return;
        }
        try {
            current = new Link(SpeechSocket.connect());
        } catch (IOException | ErrnoException failed) {
            retry();
            return;
        }
        run();
    }

    private void retry() {
        if (!closed) {
            handler.postDelayed(reconnect, retryMillis);
            retryMillis = Math.min(30_000, 2 * retryMillis);
        }
    }

    private void run() {
        workPosted.set(false);
        Link link = current;
        if (closed) {
            if (link != null) {
                drop(link, "shutdown");
            }
            handler.removeCallbacks(reconnect);
            reader.quitSafely();
            return;
        }
        if (link != null) {
            maintain(link);
            if (current == link) {
                queue().addOnFileDescriptorEventListener(link.socket.fd, events(link), link.ready);
            }
        }
    }

    private static MessageQueue queue() {
        return Looper.myQueue();
    }

    private int ready(Link link, int events) {
        if (current != link) {
            return 0;
        }
        try {
            if ((events & (EVENT_ERROR | EVENT_INPUT)) != 0) {
                read(link);
            }
        } catch (SpeechWire.InvalidFrame invalid) {
            drop(link, invalid.getMessage());
        } catch (IOException | ErrnoException failed) {
            drop(link, "io");
        }
        if (current == link) {
            maintain(link);
        }
        return current == link ? events(link) : 0;
    }

    private int events(Link link) {
        return EVENT_INPUT | EVENT_ERROR | (link.state.wantsWrite() ? EVENT_OUTPUT : 0);
    }

    private void read(Link link) throws IOException, ErrnoException {
        // Yield between bursts so a local stop and the writer also get a turn.
        for (int burst = 0; burst < 8 && !link.state.closed(); burst++) {
            link.buffer.clear();
            int count = link.socket.read(link.buffer);
            if (count <= 0) {
                if (count < 0) {
                    drop(link, "io");
                }
                return;
            }
            long now = link.now();
            link.buffer.flip();
            link.input.accept(link.buffer, packet -> {
                link.partialSince = -1;
                link.state.receive(packet);
            });
            if (link.input.partial() && link.partialSince < 0) {
                link.partialSince = now;
            }
        }
    }

    private void maintain(Link link) {
        try {
            if (link.state.closed()) {
                drop(link, "io");
                return;
            }
            long now = link.now();
            if (expired(link.partialSince, now) || expired(link.writeSince, now)) {
                drop(link, "frame_deadline");
                return;
            }
            link.state.tick();
            if (link.state.closed()) {
                drop(link, "io");
                return;
            }
            // The descriptor is nonblocking. Serialize each physical write against a close.
            synchronized (link.state) {
                for (var write = link.state.nextWrite(); write != null; write = link.state.nextWrite()) {
                    if (link.writeSince < 0) {
                        link.writeSince = now;
                    }
                    if (link.socket.write(write.bytes) == 0) {
                        break;
                    }
                    if (!write.bytes.hasRemaining()) {
                        link.state.written(write);
                        link.writeSince = -1;
                    }
                }
            }
            if (!link.state.wantsWrite()) {
                link.writeSince = -1;
            }
            if (link.state.paired()) {
                retryMillis = 1000;
            }
            handler.removeCallbacks(timer);
            long delay = link.state.timerDelay();
            if (link.partialSince >= 0 || link.writeSince >= 0) {
                delay = delay < 0 ? 1000 : Math.min(delay, 1000);
            }
            if (delay >= 0) {
                handler.postDelayed(timer, delay);
            }
        } catch (SpeechWire.InvalidFrame invalid) {
            drop(link, invalid.getMessage());
        } catch (IOException | ErrnoException failed) {
            drop(link, "io");
        }
    }

    private static boolean expired(long start, long now) {
        return start >= 0 && now - start >= SpeechSession.FRAME_MILLIS;
    }

    private void drop(Link link, String reason) {
        if (current != link) {
            return;
        }
        current = null;
        link.state.close(reason);
        queue().removeOnFileDescriptorEventListener(link.socket.fd);
        try {
            link.socket.close();
        } catch (IOException ignored) {
            // The descriptor has already been removed from the looper.
        }
        retry();
    }
}
