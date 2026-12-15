// SPDX-License-Identifier: GPL-2.0-or-later
package com.android.server.clipboard;

import android.provider.KernariumClipboardSetup;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.PriorityQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.function.Consumer;

/** The Android API surface used by the real monitor, with a manual clock and a stream per fd. */
final class ClipboardPlatformFake {
    public static final class Context {
        final ContentResolver resolver = new ContentResolver();
        final KeyguardManager keyguard = new KeyguardManager();
        final UserManager users = new UserManager();

        public <T> T getSystemService(Class<T> service) {
            return service.cast(service == KeyguardManager.class ? keyguard : users);
        }

        public ContentResolver getContentResolver() { return resolver; }
    }

    public static final class ContentResolver {
        Object clipboardLock;
        boolean setup = true;
        int reads;
        ContentObserver observer;

        public void registerContentObserver(String uri, boolean descendants, ContentObserver observer, int user) {
            this.observer = observer;
        }

        void changeSetup(boolean complete) {
            setup = complete;
            KernariumClipboardSetup.changed();
        }

        void changed() { observer.handler.post(() -> observer.onChange(false)); }
    }

    public abstract static class ContentObserver {
        final Handler handler;

        public ContentObserver(Handler handler) { this.handler = handler; }
        public abstract void onChange(boolean selfChange);
    }

    public static final class Settings {
        public static final class Secure {
            public static final String USER_SETUP_COMPLETE = "user_setup_complete";

            public static String getUriFor(String name) { return name; }

            public static int getIntForUser(ContentResolver resolver, String key, int fallback, int user) {
                if (Thread.holdsLock(resolver.clipboardLock)) {
                    throw new AssertionError("settings provider read under clipboard lock");
                }
                ++resolver.reads;
                return resolver.setup ? 1 : 0;
            }
        }
    }

    public static final class Binder {
        static int caller = 7;
        public static long clearCallingIdentity() { return 0; }
        public static void restoreCallingIdentity(long identity) {}
        public static int getCallingPid() { return caller; }
    }
    public static final class Process {
        public static int myPid() { return 5; }
    }
    public static final class SystemProperties {
        static String clipboard = "";
        public static String get(String key) { return clipboard; }
    }
    public static final class Build { public static final boolean IS_DEBUGGABLE = false; }
    public static final class Slog {
        public static void w(String tag, String message) {}
        public static void d(String tag, String message) {}
    }

    public static final class KeyguardManager {
        private Executor executor;
        private Consumer<Boolean> listener;
        public void addKeyguardLockedStateListener(Executor executor, Consumer<Boolean> listener) {
            this.executor = executor;
            this.listener = listener;
        }
        void dispatch(boolean locked) { executor.execute(() -> listener.accept(locked)); }
    }

    public static final class WindowManagerInternal {
        boolean showing;
        public boolean isKeyguardShowing() { return showing; }
    }

    public static final class Pair<A, B> {
        public final A first;
        public final B second;
        Pair(A first, B second) { this.first = first; this.second = second; }
    }
    public static final class ActivityManagerInternal {
        int current;
        int target = UserHandle.USER_NULL;
        int reads;
        public Pair<Integer, Integer> getCurrentAndTargetUserIds() {
            ++reads;
            return new Pair<>(current, target);
        }
    }

    public static final class ActivityManager {
        private static final ActivityManager SERVICE = new ActivityManager();
        UserSwitchObserver observer;
        public static ActivityManager getService() { return SERVICE; }
        public void registerUserSwitchObserver(UserSwitchObserver observer, String tag) throws RemoteException {
            this.observer = observer;
        }
    }

    public abstract static class UserSwitchObserver {
        public void onBeforeUserSwitching(int user, IRemoteCallback reply) {}
        public void onUserSwitchComplete(int user) {}
    }

    public interface IRemoteCallback { void sendResult(Object result) throws RemoteException; }
    public static final class RemoteException extends Exception {}
    public static final class UserHandle {
        public static final int USER_NULL = -10000;
        public static final int USER_ALL = -1;
    }
    public static final class UserInfo {
        public boolean isFull() { return true; }
    }
    public static final class UserManager {
        public UserInfo getUserInfo(int user) { return new UserInfo(); }
    }

    public static final class ClipData {
        private final Item item;
        private final ClipDescription description = new ClipDescription();
        private ClipData(String plain, String html) { item = new Item(plain, html); }
        public static ClipData newPlainText(String label, String plain) { return new ClipData(plain, null); }
        public static ClipData newHtmlText(String label, String plain, String html) { return new ClipData(plain, html); }
        public int getItemCount() { return 1; }
        public Item getItemAt(int index) { return item; }
        public ClipDescription getDescription() { return description; }
        public record Item(String plain, String html) {
            public String getText() { return plain; }
            public String getHtmlText() { return html; }
        }
    }
    public static final class ClipDescription {
        public static final String EXTRA_IS_SENSITIVE = "sensitive";
        private PersistableBundle extras;
        public void setExtras(PersistableBundle extras) { this.extras = extras; }
        public PersistableBundle getExtras() { return extras; }
    }
    public static final class PersistableBundle {
        public void putBoolean(String key, boolean value) {}
        public boolean getBoolean(String key) { return false; }
    }

    public static final class SystemClock {
        static volatile long time;
        public static long uptimeMillis() { return time; }
    }
    public static final class HandlerThread {
        static Handler latest;
        private final Handler handler = new Handler();
        public HandlerThread(String name) { latest = handler; }
        public void start() {}
        public Handler getThreadHandler() { return handler; }
    }
    public static final class Handler {
        private record Task(long time, long order, Runnable action) {}
        private final PriorityQueue<Task> events = new PriorityQueue<>(
                Comparator.comparingLong(Task::time).thenComparingLong(Task::order));
        private long order;

        public boolean post(Runnable action) { return postDelayed(action, 0); }
        public synchronized boolean postDelayed(Runnable action, long delay) {
            events.add(new Task(SystemClock.time + delay, order++, action));
            return true;
        }

        void pump() {
            for (int n = 0; n < 1000; ++n) {
                Task task;
                synchronized (this) {
                    if (events.isEmpty() || events.peek().time > SystemClock.time) {
                        return;
                    }
                    task = events.remove();
                }
                task.action.run();
            }
            throw new AssertionError("event loop did not become idle");
        }

        void advance(long millis) {
            SystemClock.time += millis;
            pump();
        }
    }

    public static final class UnixSocketAddress {
        public static UnixSocketAddress createFileSystem(String path) { return new UnixSocketAddress(); }
    }
    public static final class IoThread extends Thread {
        static String failStart;

        public IoThread(Runnable action, String name) { super(action, name); }

        @Override
        public synchronized void start() {
            if (getName().equals(failStart)) {
                throw new IllegalStateException("injected thread start failure");
            }
            super.start();
        }
    }

    public static final class FileDescriptor {
        final ArrayDeque<Byte> fromHost = new ArrayDeque<>();
        private final ByteArrayOutputStream toHost = new ByteArrayOutputStream();
        final CountDownLatch writerSampled = new CountDownLatch(1);
        final CountDownLatch resumeWriter = new CountDownLatch(1);
        volatile boolean pauseAfterWritePoll;
        boolean writePolled;
        boolean shut;
        volatile String closedBy;
        volatile int closes;
        volatile int ioAfterClose;
        volatile boolean peerGone;
        volatile int brokenPipeWrites;
        volatile Thread reader;
        volatile int firstReadTimeout = Integer.MIN_VALUE;

        public boolean valid() {
            boolean valid = closedBy == null;
            if (Thread.currentThread().getName().endsWith("-writer") && writePolled) {
                writePolled = false;
                if (pauseAfterWritePoll) {
                    pauseAfterWritePoll = false;
                    writerSampled.countDown();
                    try {
                        if (!resumeWriter.await(5, TimeUnit.SECONDS)) {
                            throw new AssertionError("paused writer was not released");
                        }
                    } catch (InterruptedException e) {
                        throw new AssertionError(e);
                    }
                }
            }
            return valid;
        }

        synchronized void send(byte[] bytes) {
            for (byte value : bytes) {
                fromHost.add(value);
            }
            notifyAll();
        }

        synchronized byte[] take() {
            byte[] bytes = toHost.toByteArray();
            toHost.reset();
            return bytes;
        }
    }
    public static final class StructPollfd {
        public FileDescriptor fd;
        public short events;
    }
    public static final class OsConstants {
        public static final int AF_UNIX = 1, SOCK_STREAM = 2, SOCK_CLOEXEC = 4, SOCK_NONBLOCK = 8;
        public static final int SHUT_RDWR = 2, POLLIN = 1, POLLOUT = 2;
        public static final int EAGAIN = 11, EINTR = 4, EPIPE = 32;
    }
    public static final class ErrnoException extends Exception {
        public final int errno;
        ErrnoException(int errno) { this.errno = errno; }
    }
    public static final class Os {
        static final List<FileDescriptor> sockets = new ArrayList<>();
        static boolean failConnect;
        public static FileDescriptor socket(int family, int type, int protocol) throws ErrnoException {
            FileDescriptor fd = new FileDescriptor();
            sockets.add(fd);
            return fd;
        }
        public static void connect(FileDescriptor fd, UnixSocketAddress address) throws IOException {
            if (failConnect) {
                throw new IOException("connect refused");
            }
        }
        public static void shutdown(FileDescriptor fd, int mode) throws ErrnoException {
            synchronized (fd) {
                fd.shut = true;
                fd.notifyAll();
            }
        }
        public static void close(FileDescriptor fd) throws ErrnoException {
            synchronized (fd) {
                ++fd.closes;
                fd.closedBy = Thread.currentThread().getName();
                // Closing an fd is not a wakeup for poll on an invalid descriptor.
            }
        }
        public static int poll(StructPollfd[] fds, int timeout) throws ErrnoException {
            StructPollfd poll = fds[0];
            FileDescriptor fd = poll.fd;
            synchronized (fd) {
                if (fd.closedBy != null) {
                    ++fd.ioAfterClose;
                    throw new AssertionError("poll received a closed descriptor");
                }
                if (poll.events == OsConstants.POLLOUT) {
                    fd.writePolled = true;
                    return 1;
                }
                if (fd.reader == null) {
                    fd.firstReadTimeout = timeout;
                    fd.reader = Thread.currentThread();
                }
                if (fd.fromHost.isEmpty() && !fd.shut) {
                    try {
                        fd.wait(timeout < 0 ? 0 : Math.max(timeout, 1));
                    } catch (InterruptedException e) {
                        throw new ErrnoException(OsConstants.EINTR);
                    }
                }
                return fd.fromHost.isEmpty() && !fd.shut ? 0 : 1;
            }
        }
        public static int read(FileDescriptor fd, byte[] bytes, int offset, int count) throws ErrnoException {
            synchronized (fd) {
                if (fd.closedBy != null) {
                    ++fd.ioAfterClose;
                    throw new AssertionError("read received a closed descriptor");
                }
                int got = Math.min(count, fd.fromHost.size());
                for (int index = 0; index < got; ++index) {
                    bytes[offset + index] = fd.fromHost.remove();
                }
                if (got == 0 && !fd.shut) {
                    throw new ErrnoException(OsConstants.EAGAIN);
                }
                return got;
            }
        }
        public static int write(FileDescriptor fd, byte[] bytes, int offset, int count) throws ErrnoException {
            synchronized (fd) {
                if (fd.closedBy != null) {
                    ++fd.ioAfterClose;
                    throw new AssertionError("send received a closed descriptor");
                }
                if (fd.shut || fd.peerGone) {
                    ++fd.brokenPipeWrites;
                    throw new ErrnoException(OsConstants.EPIPE);
                }
                fd.toHost.write(bytes, offset, count);
                return count;
            }
        }
    }

    private ClipboardPlatformFake() {}
}
