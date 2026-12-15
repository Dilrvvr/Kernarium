// SPDX-License-Identifier: GPL-2.0-or-later
package com.android.server.clipboard;

import static com.android.server.clipboard.ClipboardPlatformFake.*;
import static com.android.server.clipboard.KernariumClipboardWire.*;

import android.provider.KernariumClipboardSetup;

import java.io.ByteArrayOutputStream;
import java.lang.reflect.InvocationTargetException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;

/** Exercises the production monitor, including its reader and writer, against fake Android services. */
public final class ClipboardMonitorTest {
    private static void check(boolean ok, String message) {
        if (!ok) {
            throw new AssertionError(message);
        }
    }

    private record Report(int kind, int flags, long epoch, long session, long id, int eligibility, int reason,
                          byte[] body) {}

    private static final class Rig implements AutoCloseable, KernariumClipboardMonitor.Store {
        final Object lock = new Object();
        final Context context = new Context();
        final ActivityManagerInternal activity = new ActivityManagerInternal();
        final WindowManagerInternal windows = new WindowManagerInternal();
        final KernariumClipboardMonitor monitor = new KernariumClipboardMonitor(context, lock, this, activity, windows);
        final ClipboardBindings binding;
        final Map<Integer, ClipboardBindings.Clipboard> clips = new HashMap<>();
        final Handler events = HandlerThread.latest;
        final ByteArrayOutputStream output = new ByteArrayOutputStream();
        final List<Report> reports = new ArrayList<>();
        FileDescriptor stream;
        long epoch;
        long session;
        long mark;

        Rig(boolean start, boolean setup) {
            SystemClock.time = 0;
            SystemProperties.clipboard = "1";
            Os.sockets.clear();
            Os.failConnect = false;
            binding = new ClipboardBindings(monitor);
            context.resolver.clipboardLock = lock;
            context.resolver.setup = setup;
            KernariumClipboardSetup.startTracking();
            if (start) {
                monitor.start();
                events.pump();
            }
        }

        private ClipboardBindings.Clipboard clipboard(int user) {
            return clips.computeIfAbsent(user, id -> new ClipboardBindings.Clipboard(id, 0));
        }

        @Override
        public ClipData clip(int user) { return clipboard(user).primaryClip; }

        @Override
        public boolean set(int user, ClipData content, KernariumClipboardMonitor.Token token) {
            binding.mutate(clipboard(user), content, token);
            return true;
        }

        void copy(int user, String text) {
            synchronized (lock) {
                binding.mutate(clipboard(user), ClipData.newPlainText("", text), null);
            }
        }

        void virtualCopy() {
            synchronized (lock) {
                binding.mutate(new ClipboardBindings.Clipboard(0, 42), ClipData.newPlainText("", "virtual"), null);
            }
        }

        void waitFor(BooleanSupplier ready, String message) throws InterruptedException {
            long until = System.nanoTime() + 1_500_000_000L;
            do {
                events.pump();
                collect();
                if (ready.getAsBoolean()) {
                    return;
                }
                Thread.sleep(1);
            } while (System.nanoTime() < until);
            throw new AssertionError(message);
        }

        void connect() throws InterruptedException {
            int count = Os.sockets.size();
            events.advance(100);
            check(Os.sockets.size() == count + 1, "monitor did not reconnect");
            stream = Os.sockets.get(count);
            reports.clear();
            output.reset();
            Report hello = take(HELLO_G);
            epoch = hello.epoch;
            session = hello.session;
            mark = 0;
            send(HELLO_H, 0, session, null);
            take(STATE);
            take(NOTICE);
        }

        void send(int kind, long id, long session, byte[] body) {
            Frame frame = new Frame(kind, 0, epoch, session, id, 0, 0, 0, 0, body);
            stream.send(frame.header());
            if (body != null) {
                stream.send(body);
            }
        }

        Report take(int kind) throws InterruptedException {
            waitFor(() -> !reports.isEmpty(), "no report waiting for kind " + kind);
            Report report = reports.remove(0);
            check(report.kind == kind, "unexpected report kind " + report.kind + " while waiting for " + kind);
            return report;
        }

        void onlyMark() throws InterruptedException {
            send(MARK, ++mark, session, null);
            take(MARK_ECHO);
        }

        private void collect() {
            if (stream == null) {
                return;
            }
            output.writeBytes(stream.take());
            byte[] bytes = output.toByteArray();
            ByteBuffer frames = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
            while (frames.remaining() >= HEADER) {
                int start = frames.position();
                int size = frames.getInt() + 4;
                if (bytes.length - start < size) {
                    frames.position(start);
                    break;
                }
                check(frames.get() == VERSION, "version");
                int kind = Byte.toUnsignedInt(frames.get());
                int flags = Short.toUnsignedInt(frames.getShort());
                long epoch = frames.getLong(), session = frames.getLong(), id = frames.getLong();
                frames.getLong();
                int eligibility = Byte.toUnsignedInt(frames.get());
                frames.get();
                int reason = Byte.toUnsignedInt(frames.get());
                frames.get();
                byte[] body = new byte[size - HEADER];
                frames.get(body);
                reports.add(new Report(kind, flags, epoch, session, id, eligibility, reason, body));
            }
            output.reset();
            output.write(bytes, frames.position(), frames.remaining());
        }

        @Override
        public void close() throws Exception {
            for (FileDescriptor fd : Os.sockets) {
                Os.shutdown(fd, OsConstants.SHUT_RDWR);
                Thread reader = fd.reader;
                if (reader != null) {
                    reader.join(1500);
                }
            }
        }
    }

    private static void reader() throws Exception {
        try (Rig rig = new Rig(true, false)) {
            Os.failConnect = true;
            rig.events.advance(100);
            check(Os.sockets.get(0).closedBy != null && Os.sockets.get(0).reader == null,
                    "failed connection did not close its own descriptor");
        }
        try (Rig rig = new Rig(true, false)) {
            for (int attempt = 0; attempt < 3; ++attempt) {
                rig.connect();
                FileDescriptor fd = rig.stream;
                check(fd.firstReadTimeout == -1, "idle read used a periodic poll timeout");
                rig.send(MARK, 1, rig.session, null);
                rig.take(MARK_ECHO);
                rig.send(MARK, 1, rig.session, null);
                rig.waitFor(() -> fd.closes != 0, "descriptor not closed after replay reset");
                fd.reader.join(1500);
                check(!fd.reader.isAlive(), "reader survived callback reset");
                check(fd.closes == 1 && fd.ioAfterClose == 0, "replay reset violated descriptor lifetime");
            }
        }
        System.out.println("PASS monitor reader releases descriptor across replay reconnects");
    }

    private static void disconnect() throws Exception {
        try (Rig rig = new Rig(true, false)) {
            rig.connect();
            FileDescriptor fd = rig.stream;
            fd.pauseAfterWritePoll = true;
            rig.send(MARK, 1, rig.session, null);
            rig.waitFor(() -> fd.writerSampled.getCount() == 0, "writer did not sample a valid descriptor");
            int closesBeforeWriterResumed;
            try {
                rig.send(MARK, 1, rig.session, null);
                rig.waitFor(() -> !fd.reader.isAlive(), "reader did not exit during disconnect");
                closesBeforeWriterResumed = fd.closes;
            } finally {
                fd.resumeWriter.countDown();
            }
            rig.waitFor(() -> fd.closes != 0 && (fd.brokenPipeWrites != 0 || fd.ioAfterClose != 0),
                    "resumed writer did not finish its pending send");
            check(fd.ioAfterClose == 0, "writer called I/O on a closed descriptor");
            check(closesBeforeWriterResumed == 0 && fd.closes == 1,
                    "descriptor was not closed exactly once after the writer resumed");
        }
        System.out.println("PASS monitor disconnect keeps descriptor alive for the paused writer and closes once");
    }

    private static void brokenPipe() throws Exception {
        try (Rig rig = new Rig(true, false)) {
            rig.connect();
            FileDescriptor fd = rig.stream;
            fd.peerGone = true;
            rig.send(MARK, 1, rig.session, null);
            rig.waitFor(() -> fd.closes != 0, "broken write did not reset the connection");
            check(fd.brokenPipeWrites == 1 && fd.closes == 1 && fd.ioAfterClose == 0,
                    "broken write did not retire its descriptor safely");
            rig.connect();
            rig.onlyMark();
        }
        System.out.println("PASS monitor resets and reconnects after EPIPE on a stream write");
    }

    private static void partialStart() throws Exception {
        Class<?> type = Class.forName(KernariumClipboardMonitor.class.getName() + "$Connection");
        var constructor = type.getDeclaredConstructor(KernariumClipboardMonitor.class, FileDescriptor.class,
                long.class);
        var start = type.getDeclaredMethod("startIo", Runnable.class, String.class);
        var close = type.getDeclaredMethod("close");
        constructor.setAccessible(true);
        start.setAccessible(true);
        close.setAccessible(true);
        try (Rig rig = new Rig(false, false)) {
            // Exercise the same registration path with either I/O thread as the only survivor.
            for (String survivor : List.of("reader", "writer")) {
                FileDescriptor fd = Os.socket(0, 0, 0);
                Object connection = constructor.newInstance(rig.monitor, fd, 1L);
                CountDownLatch resume = new CountDownLatch(1);
                start.invoke(connection, (Runnable) () -> {
                    try {
                        check(resume.await(5, TimeUnit.SECONDS), "partial start survivor was not released");
                    } catch (InterruptedException e) {
                        throw new AssertionError(e);
                    }
                }, survivor);
                IoThread.failStart = survivor.equals("reader") ? "writer" : "reader";
                try {
                    try {
                        start.invoke(connection, (Runnable) () -> {}, IoThread.failStart);
                        throw new AssertionError("injected thread start unexpectedly succeeded");
                    } catch (InvocationTargetException e) {
                        check(e.getCause() instanceof IllegalStateException, "wrong thread start failure");
                    }
                    close.invoke(connection);
                    check(fd.shut && fd.closes == 0, "partial start closed before the survivor finished");
                } finally {
                    IoThread.failStart = null;
                    resume.countDown();
                }
                rig.waitFor(() -> fd.closes != 0, "partial start descriptor did not close");
                close.invoke(connection);
                check(fd.closes == 1, "partial start closed more than once");
            }
        }
        System.out.println("PASS monitor closes exactly once after either partial I/O thread start");
    }

    private static void hook() throws Exception {
        // Keep setup closed so the hook can be exercised even before the setup-cache fix.
        try (Rig rig = new Rig(true, false)) {
            rig.connect();
            rig.copy(0, "foreground");
            Report report = rig.take(NOTICE);
            check(report.id == 1 && report.reason == 5, "clipboard mutation hook lost its report");
            rig.copy(12, "background");
            rig.virtualCopy();
            rig.onlyMark();
        }
        System.out.println("PASS ClipboardService mutation hook reaches the monitor and filters users and devices");
    }

    private static void setup() throws Exception {
        try (Rig rig = new Rig(true, false)) {
            rig.connect();
            rig.context.resolver.changeSetup(true);
            rig.context.resolver.changed();
            check(rig.take(STATE).eligibility == ELIGIBLE, "setup observer did not reopen");
            int reads = rig.context.resolver.reads;
            rig.copy(0, "copy");
            rig.take(CLIP);
            rig.send(SET, 1, rig.session, encodeBody("set", null, 3, 0));
            check((rig.take(ACK).flags & APPLIED) != 0, "SET after setup");
            check(rig.context.resolver.reads == reads, "points of use queried the provider");
        }
        System.out.println("PASS monitor setup observer refresh without provider I/O under clipboard lock");
    }

    private static void setupRevoked() throws Exception {
        try (Rig rig = new Rig(true, true)) {
            rig.connect();
            int reads = rig.context.resolver.reads;
            rig.context.resolver.changeSetup(false);
            // The provider already published revocation; its observer has not run.
            rig.send(SET, 1, rig.session, encodeBody("set", null, 3, 0));
            Report ack = rig.take(ACK);
            check((ack.flags & APPLIED) == 0 && ack.reason == 5 && rig.clip(0) == null,
                    "SET entered after setup revocation and before its callback");
            rig.copy(0, "copy during revocation");
            Report notice = rig.take(NOTICE);
            check(notice.reason == 5 && (notice.flags & DEFERRED) == 0,
                    "copy stamped eligible after setup revocation and before its callback");
            check(rig.context.resolver.reads == reads, "points of use queried the provider");
            rig.context.resolver.changed();
            check(rig.take(STATE).eligibility == SETUP, "observer did not settle setup revocation");
            rig.context.resolver.changeSetup(true);
            rig.send(SET, 2, rig.session, encodeBody("set", null, 3, 0));
            check(rig.take(ACK).reason == 5, "SET preceded the observed setup grant");
            rig.context.resolver.changed();
            check(rig.take(STATE).eligibility == ELIGIBLE, "observer did not settle setup grant");
            rig.onlyMark();
        }
        System.out.println("PASS monitor refuses SET and stamps copies ineligible before setup revocation callback");
    }

    private static void release(boolean deliveredLock) throws Exception {
        try (Rig rig = new Rig(true, true)) {
            rig.connect();
            rig.copy(0, "eligible");
            rig.windows.showing = true;
            Report deferred = rig.take(NOTICE);
            check((deferred.flags & DEFERRED) != 0, "eligible copy was not deferred");
            rig.send(SET, 1, rig.session, encodeBody("set", null, 3, 0));
            check(rig.take(ACK).reason == 4, "in-flight SET entered while keyguard showed");
            // Even an unlock notification must wait for the live guard.
            rig.context.keyguard.dispatch(false);
            check(rig.take(STATE).eligibility == LOCKED, "stale unlock reopened a live lock");
            rig.windows.showing = false;
            if (deliveredLock) {
                rig.context.keyguard.dispatch(true);
            }
            rig.context.keyguard.dispatch(false);
            check(rig.take(STATE).eligibility == ELIGIBLE, "confirmed unlock did not reopen");
            Report release = rig.take(CLIP);
            check((release.flags & RELEASE) != 0 && release.id == deferred.id
                    && Arrays.equals(release.body, encodeBody("eligible", null, 8, 0)),
                    "G14 did not release the withheld eligible copy");
            rig.context.keyguard.dispatch(false);
            rig.onlyMark();

            // Reopen live state before delivering either ordered notification.
            rig.copy(0, "second");
            rig.windows.showing = true;
            Report second = rig.take(NOTICE);
            check((second.flags & DEFERRED) != 0, "second eligible copy was not deferred");
            rig.windows.showing = false;
            if (deliveredLock) {
                rig.context.keyguard.dispatch(true);
                check(rig.take(STATE).eligibility == LOCKED, "ordered lock notification was lost");
            }
            rig.context.keyguard.dispatch(false);
            if (deliveredLock) {
                check(rig.take(STATE).eligibility == ELIGIBLE, "ordered unlock was lost");
            }
            check(rig.take(CLIP).id == second.id, "deferred copy missing after delayed callbacks");
            rig.context.keyguard.dispatch(false);
            rig.onlyMark();

            rig.windows.showing = true;
            rig.copy(0, "locked");
            check((rig.take(NOTICE).flags & DEFERRED) == 0, "copy made while locked was deferred");
            rig.windows.showing = false;
            rig.context.keyguard.dispatch(false);
            rig.onlyMark();
        }
        System.out.println("PASS G14 releases one copy after " + (deliveredLock ? "ordered" : "coalesced")
                + " callbacks and discards locked copies");
    }

    private static void attribution(boolean enabled) throws Exception {
        SystemProperties.clipboard = enabled ? "1" : "";
        Context context = new Context();
        KernariumClipboardMonitor monitor = new KernariumClipboardMonitor(
                context, new Object(), null, new ActivityManagerInternal(), new WindowManagerInternal());
        ClipboardBindings gate = new ClipboardBindings(monitor);
        Binder.caller = 7;
        boolean refused = false;
        try {
            gate.reserve("android");
        } catch (SecurityException e) {
            refused = true;
        }
        check(refused == enabled, "source reservation disagrees with boot property");
        check(ClipboardBindings.SystemUi.ALLOWED_PACKAGES.contains("android") == enabled,
                "SystemUI source trust disagrees with boot property");
        Binder.caller = ClipboardPlatformFake.Process.myPid();
        gate.reserve("android");
        check(ClipboardBindings.SystemUi.ALLOWED_PACKAGES.contains("com.android.shell"),
                "platform overlay suppressors changed");
        System.out.println("PASS clipboard source reservation and SystemUI trust on " + (enabled ? "On" : "Off") + " boot");
    }

    private static void userSwitch() throws Exception {
        try (Rig rig = new Rig(true, true)) {
            rig.connect();
            rig.activity.target = 12;
            ActivityManager.getService().observer.onBeforeUserSwitching(12, result -> {});
            rig.take(STATE);
            rig.waitFor(() -> rig.stream.closedBy != null, "switch did not close its old connection");
            rig.events.pump();
            rig.activity.current = 12;
            ActivityManager.getService().observer.onUserSwitchComplete(12);
            rig.events.pump();
            rig.connect();
            int reads = rig.activity.reads;
            for (int tick = 0; tick < 160; ++tick) {
                rig.events.advance(100);
            }
            check(rig.activity.reads - reads <= 12, "user-switch retry did not back off");
            rig.activity.target = UserHandle.USER_NULL;
            rig.events.advance(5000);
            check(rig.take(STATE).eligibility == ELIGIBLE, "switch retry stopped before target cleared");
            rig.copy(12, "current");
            rig.take(CLIP);
        }
        System.out.println("PASS monitor resumes after a delayed switch target clears");
    }

    public static void main(String[] args) {
        try {
            switch (args[0]) {
                case "reader" -> reader();
                case "disconnect" -> disconnect();
                case "broken-pipe" -> brokenPipe();
                case "partial-start" -> partialStart();
                case "hook" -> hook();
                case "setup" -> setup();
                case "setup-revoked" -> setupRevoked();
                case "release" -> release(true);
                case "coalesced" -> release(false);
                case "off" -> attribution(false);
                case "on" -> attribution(true);
                case "switch" -> userSwitch();
                default -> throw new AssertionError(args[0]);
            }
        } catch (Throwable problem) {
            problem.printStackTrace();
            System.exit(1);
        }
        System.exit(0);
    }
}
