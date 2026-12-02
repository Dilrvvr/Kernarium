// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.io.IOException;
import java.util.ArrayDeque;
import java.util.Arrays;

/**
 * What the tool does with the platform's media sessions and the host's commands, as a machine
 * with no thread and no platform class: the caller says what happened and what time it is.
 * {@link Runner} drives it on Android; the JVM tests drive it with a script.
 *
 * <p>The host is told the whole state of one session in every NOW, never a difference. The tool
 * reads the platform at most every {@link Protocol#MIN_INTERVAL_MS}, sends a NOW only when
 * something the host shows or acts on changed (the position only when it jumped), and sends no
 * picture more often than {@link Protocol#ARTWORK_INTERVAL_MS} or in more than
 * {@link Protocol#ARTWORK_BYTES_PER_MINUTE} bytes a minute. So whatever an application does with its
 * session, the stream carries a bounded number of bounded frames.
 *
 * <p>Every one of those limits is kept at the operation it limits, by the clock's own reading
 * taken there: a read of the platform, a conversion of a picture or a call to a session can take
 * a long time, and the time that the caller gave when it called says nothing of when the frame
 * is written or the session is asked. A limit counts from the end of the operation it limits, so
 * that an operation that blocks cannot let the next one come early.
 *
 * <p>Order on the stream: HELLO first, then the first NOW at once; an ARTWORK always comes right
 * before the NOW that names it, and the host keeps the last ARTWORK it took until the stream ends,
 * so a NOW names that picture or none. A RESULT follows its command as soon as the command was
 * carried out or refused. One instance is not thread safe.
 */
final class Bridge {
    /** The platform's media sessions, as the tool needs them. */
    interface Platform {
        /** The session that the host is told about as it is now, or null when none qualifies. */
        Snapshot read() throws Exception;

        /** The picture that {@code key} (from a snapshot) names, or null when it cannot be read. */
        PixelSource loadArtwork(Object key) throws Exception;

        /**
         * Asks the session of {@code session} to do {@code op} (never {@link Protocol#OP_TOGGLE}:
         * the tool has chosen play or pause). Returns {@link Protocol#STATUS_SENT} or
         * {@link Protocol#STATUS_FAILED}.
         */
        int dispatch(Snapshot session, int op, long argumentMs) throws Exception;
    }

    /** Where frames go; one call writes one whole frame. */
    interface Sink {
        void write(byte[] frame) throws IOException;
    }

    /** The platform kept failing: the tool cannot do its job, and the host should start it again. */
    static final class FatalException extends Exception {
        private static final long serialVersionUID = 1L;

        FatalException(String message, Throwable cause) {
            super(message, cause);
        }
    }

    /** The time returned by {@link #step} when nothing is waiting on time. */
    static final long NEVER = Long.MAX_VALUE;
    /** How many reads in a row may fail before the tool ends. */
    static final int MAX_READ_FAILURES = 5;
    /** How long after a failed read the next one is tried. */
    static final long READ_RETRY_MS = 1000;

    // Required PlaybackState actions of each operation (PlaybackState.ACTION_*).
    private static final long ACTION_STOP = 1L << 0;
    private static final long ACTION_PAUSE = 1L << 1;
    private static final long ACTION_PLAY = 1L << 2;
    private static final long ACTION_REWIND = 1L << 3;
    private static final long ACTION_SKIP_TO_PREVIOUS = 1L << 4;
    private static final long ACTION_SKIP_TO_NEXT = 1L << 5;
    private static final long ACTION_FAST_FORWARD = 1L << 6;
    private static final long ACTION_SEEK_TO = 1L << 8;
    private static final long ACTION_PLAY_PAUSE = 1L << 9;

    private final Platform platform;
    private final Sink sink;
    private final int version;
    private final Runner.Clock clock;

    private boolean started;
    private boolean dirty;
    private long sampled;
    private long lastReadAt = -1;
    private long lastNowAt = -1;
    /** What the last read said, for the commands: they never read the platform themselves. */
    private Snapshot lastRead;
    private boolean lastReadKnown;
    private long retryAt = NEVER;
    private long artworkRetryAt = NEVER;
    private int failures;

    private long serial;
    private boolean sentAny;
    private boolean sentPresent;
    private Snapshot sentSnapshot;
    private long sentAt;
    private long sentArtworkId;

    /** The picture last converted: the object the platform named it by, its pixels, and what it came to (null if it failed). */
    private Object cachedKey;
    private PixelSource cachedSource;
    private Artwork cachedArtwork;
    /** The id and the digest of the picture the host holds, the last ARTWORK written; 0 and null before the first. */
    private long lastArtworkId;
    private byte[] heldDigest;
    private long lastArtworkAt = -1;
    private final ArrayDeque<long[]> artworkWindow = new ArrayDeque<>();

    private final ArrayDeque<Long> commandTimes = new ArrayDeque<>();
    /**
     * What the tool last asked a session to do to its playback (play or pause, 0 for neither), with the session's state when it
     * asked and when: a toggle that comes before the read that shows the effect acts on that, not on the state last read.
     */
    private String causedPackage = "";
    private int causedOp;
    private int causedFromState;
    private long causedAt;
    /** How long the session is taken to have done what it was asked, until a read says otherwise. */
    static final long CAUSED_MS = 2000;

    Bridge(Platform platform, Sink sink, int version, Runner.Clock clock) {
        this.platform = platform;
        this.sink = sink;
        this.version = version;
        this.clock = clock;
    }

    /** The time now: the clock's reading, never before {@code floor} or any earlier reading. */
    private long sample(long floor) {
        sampled = Math.max(sampled, Math.max(floor, clock.millis()));
        return sampled;
    }

    /** Something changed in the platform's sessions (any callback); the next step reads again. */
    void poke() {
        dirty = true;
    }

    /**
     * Does whatever is due at {@code now}: HELLO and the first read at the start, a read that a
     * poke or a timer asked for, and the NOW and ARTWORK that follow from it.
     *
     * @return the time at which to call again, or {@link #NEVER} to wait for a poke or a command
     */
    long step(long now) throws IOException, FatalException {
        long at = sample(now);
        if (!started) {
            started = true;
            sink.write(Frames.hello(version));
            dirty = true;
        }
        boolean wanted = dirty || at >= retryAt || at >= artworkRetryAt;
        if (wanted) {
            // A read is at least MIN_INTERVAL_MS after the one before and after the last NOW was written, so
            // that the NOW it leads to is too: the NOW is written after the read starts.
            long due = lastReadAt < 0 ? at : lastReadAt + Protocol.MIN_INTERVAL_MS;
            if (lastNowAt >= 0) {
                due = Math.max(due, lastNowAt + Protocol.MIN_INTERVAL_MS);
            }
            if (at < due) {
                return due;
            }
            readAndSend(at);
        }
        return Math.min(retryAt, artworkRetryAt);
    }

    private void readAndSend(long start) throws IOException, FatalException {
        lastReadAt = start;
        dirty = false;
        retryAt = NEVER;
        artworkRetryAt = NEVER;
        Snapshot snapshot;
        try {
            snapshot = platform.read();
            failures = 0;
        } catch (Exception problem) {
            lastRead = null;
            lastReadKnown = false;
            if (++failures >= MAX_READ_FAILURES) {
                throw new FatalException("the media sessions cannot be read", problem);
            }
            retryAt = sample(start) + READ_RETRY_MS;
            return;
        }
        lastRead = snapshot;
        lastReadKnown = true;
        // The platform samples a session's position somewhere in its read, so the position is counted from the time before the
        // read began: it errs ahead by at most what the read took, and not behind by that much, as a time taken after would.
        if (snapshot == null) {
            if (!sentAny || sentPresent) {
                sink.write(Frames.nowAbsent(nextSerial()));
                sentAny = true;
                sentPresent = false;
                sentSnapshot = null;
                sentAt = sample(start);
                lastNowAt = sentAt;
                sentArtworkId = 0;
            }
            return;
        }
        Artwork artwork = snapshot.artworkKey == null ? null : artworkFor(snapshot.artworkKey);
        // The picture's conversion took the time it took: what may be written is judged by the time now.
        long at = sample(start);
        long artworkId = 0;
        boolean sendArtwork = false;
        if (artwork != null && Arrays.equals(artwork.digest, heldDigest)) {
            artworkId = lastArtworkId;
        } else if (artwork != null) {
            // The picture is not the one the host holds, though its id may be: it goes by an id the host does not hold.
            artworkId = artwork.idAvoiding(lastArtworkId);
            long allowedAt = artworkAllowedAt(at, artwork.payloadBytes());
            if (allowedAt <= at) {
                sendArtwork = true;
            } else {
                // Over the budget: the host shows the application's icon until the picture may go.
                artworkId = 0;
                artworkRetryAt = allowedAt;
            }
        }
        if (sentAny && sentPresent && !differs(snapshot.movedOn(start, at), artworkId, at)) {
            return;
        }
        if (sendArtwork) {
            sink.write(Frames.artwork(artworkId, artwork.width, artwork.height, artwork.rgba));
            lastArtworkId = artworkId;
            heldDigest = artwork.digest;
            lastArtworkAt = sample(at);
            artworkWindow.addLast(new long[] {lastArtworkAt, artwork.payloadBytes()});
        }
        // The position is where the playback is as the frame is written, not as the platform was read.
        long publishAt = sample(at);
        Snapshot published = snapshot.movedOn(start, publishAt);
        sink.write(Frames.now(nextSerial(), published, artworkId));
        sentAny = true;
        sentPresent = true;
        sentSnapshot = published;
        sentAt = publishAt;
        lastNowAt = sample(publishAt);
        sentArtworkId = artworkId;
    }

    private long nextSerial() {
        return (serial++) & 0xFFFFFFFFL;
    }

    /** Whether the host would learn something from a NOW for this reading. */
    private boolean differs(Snapshot now, long artworkId, long at) {
        if (artworkId != sentArtworkId || !now.sameFacts(sentSnapshot)) {
            return true;
        }
        long was = sentSnapshot.positionMs;
        if (now.positionMs < 0 || was < 0) {
            return now.positionMs != was;
        }
        // Where the last NOW said the playback would be now: it goes no further than the end of the track.
        long expected = sentSnapshot.movedOn(sentAt, at).positionMs;
        return Math.abs(now.positionMs - expected) > Protocol.SEEK_TOLERANCE_MS;
    }

    /**
     * The picture that {@code key} names, converted, or null when it is no picture that the tool will use. Every read of a
     * session's metadata gives the platform's picture as a new object, so the question is whether it is the picture that
     * was converted last: the same object, or one that {@link PixelSource#sameAs} says is the same in every pixel (and then
     * it is not converted again, whatever session or track it came with, and a picture that differs in one pixel is). Its
     * size is judged first: of a picture that is refused no pixel is read or compared.
     */
    private Artwork artworkFor(Object key) {
        if (key.equals(cachedKey)) {
            return cachedArtwork;
        }
        cachedKey = key;
        PixelSource source = null;
        try {
            source = platform.loadArtwork(key);
        } catch (Exception | OutOfMemoryError problem) {
            // a picture that cannot be loaded is none
        }
        if (source == null || !Artwork.accepts(source.width(), source.height())) {
            cachedSource = null;
            cachedArtwork = null;
            return null;
        }
        try {
            if (cachedSource != null && cachedSource.width() == source.width() && cachedSource.height() == source.height()
                    && source.sameAs(cachedSource)) {
                cachedSource = source;
                return cachedArtwork;
            }
        } catch (Exception | OutOfMemoryError problem) {
            // not known to be the same: converted
        }
        cachedSource = source;
        cachedArtwork = null;
        try {
            cachedArtwork = Artwork.from(source);
        } catch (Exception | OutOfMemoryError problem) {
            cachedArtwork = null;
        }
        return cachedArtwork;
    }

    /** The earliest time at or after {@code now} at which a picture of this size may be sent. */
    private long artworkAllowedAt(long now, long bytes) {
        long at = now;
        if (lastArtworkAt >= 0) {
            at = Math.max(at, lastArtworkAt + Protocol.ARTWORK_INTERVAL_MS);
        }
        while (!artworkWindow.isEmpty() && artworkWindow.peekFirst()[0] + 60_000 <= now) {
            artworkWindow.removeFirst();
        }
        long total = bytes;
        for (long[] entry : artworkWindow) {
            total += entry[1];
        }
        for (long[] entry : artworkWindow) {
            if (total <= Protocol.ARTWORK_BYTES_PER_MINUTE) {
                break;
            }
            at = Math.max(at, entry[0] + 60_000);
            total -= entry[1];
        }
        return at;
    }

    /**
     * Carries out one command of the host and answers it with a RESULT. At most
     * {@link Protocol#COMMANDS_PER_SECOND} are carried out in any second; the others fail at once.
     * A command never reads the platform: it goes to the session of the last read, which the
     * calls of the platform keep at most {@link Protocol#MIN_INTERVAL_MS} old.
     */
    void command(Command command, long now) throws IOException {
        sink.write(Frames.result(command.id, execute(command, sample(now))));
        dirty = true;
    }

    private int execute(Command command, long at) {
        while (!commandTimes.isEmpty() && commandTimes.peekFirst() + 1000 <= at) {
            commandTimes.removeFirst();
        }
        if (commandTimes.size() >= Protocol.COMMANDS_PER_SECOND) {
            return Protocol.STATUS_FAILED;
        }
        commandTimes.addLast(at);
        if (command.op < Protocol.OP_PLAY || command.op > Protocol.OP_STOP) {
            return Protocol.STATUS_NOT_SUPPORTED;
        }
        if (command.op == Protocol.OP_SEEK && (command.argumentMs < 0 || command.argumentMs > Protocol.MAX_MS)) {
            return Protocol.STATUS_FAILED;
        }
        if (!Protocol.isPackageName(command.packageName)) {
            return Protocol.STATUS_NO_SUCH_SESSION;
        }
        if (!lastReadKnown) {
            return Protocol.STATUS_FAILED;
        }
        Snapshot session = lastRead;
        if (session == null || !session.packageName.equals(command.packageName)) {
            return Protocol.STATUS_NO_SUCH_SESSION;
        }
        int op = command.op;
        if (op == Protocol.OP_TOGGLE) {
            boolean playing = session.isPlaying();
            if (causedOp != 0 && causedPackage.equals(session.packageName) && causedFromState == session.state
                    && at - causedAt < CAUSED_MS) {
                // The last read still shows the state that the tool asked to change: it is as it was asked.
                playing = causedOp == Protocol.OP_PLAY;
            }
            op = playing ? Protocol.OP_PAUSE : Protocol.OP_PLAY;
        }
        if ((session.actions & requiredActions(op)) == 0) {
            return Protocol.STATUS_NOT_SUPPORTED;
        }
        try {
            if (platform.dispatch(session, op, command.argumentMs) != Protocol.STATUS_SENT) {
                return Protocol.STATUS_FAILED;
            }
        } catch (Exception problem) {
            return Protocol.STATUS_FAILED;
        }
        if (op == Protocol.OP_PLAY || op == Protocol.OP_PAUSE) {
            causedPackage = session.packageName;
            causedOp = op;
            causedFromState = session.state;
            causedAt = at;
        }
        return Protocol.STATUS_SENT;
    }

    /** The actions of which the session must offer at least one for the operation to be sent. */
    static long requiredActions(int op) {
        switch (op) {
            case Protocol.OP_PLAY:
                return ACTION_PLAY | ACTION_PLAY_PAUSE;
            case Protocol.OP_PAUSE:
                return ACTION_PAUSE | ACTION_PLAY_PAUSE;
            case Protocol.OP_NEXT:
                return ACTION_SKIP_TO_NEXT;
            case Protocol.OP_PREVIOUS:
                return ACTION_SKIP_TO_PREVIOUS;
            case Protocol.OP_SEEK:
                return ACTION_SEEK_TO;
            case Protocol.OP_SKIP_FORWARD:
                return ACTION_FAST_FORWARD;
            case Protocol.OP_SKIP_BACKWARD:
                return ACTION_REWIND;
            case Protocol.OP_STOP:
                return ACTION_STOP;
            default:
                return 0;
        }
    }
}
