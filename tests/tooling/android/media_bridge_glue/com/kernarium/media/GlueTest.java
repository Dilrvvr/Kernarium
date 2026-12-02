// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import android.graphics.Bitmap;
import android.media.AudioAttributes;
import android.media.MediaFrameworkPlatformInitializer;
import android.media.MediaMetadata;
import android.media.session.MediaController;
import android.media.session.MediaSessionManager;
import android.media.session.PlaybackState;
import android.os.SystemClock;

import java.util.Arrays;

/**
 * AndroidPlatform against stand-ins that the test scripts: which sessions exist, what each read returns or throws,
 * and the callbacks that the platform would make. The stand-ins hold the platform's declarations, not its behaviour
 * (that is the guest test's): what is checked here is what the glue does with whatever the platform hands it.
 */
public final class GlueTest {
    private GlueTest() {}

    static final String ONE = "org.example.one";
    static final String TWO = "org.example.two";
    static final long ACTIONS = Fakes.ALL_ACTIONS;

    /** A wake that counts. */
    static final class Pokes {
        int count;
        final Wake wake = new Wake();

        Pokes() {
            wake.attach(() -> count++);
        }
    }

    static String text(byte[] utf8) {
        return new String(utf8, java.nio.charset.StandardCharsets.UTF_8);
    }

    /** The picture that the snapshot's key names. */
    static Object handleOf(Snapshot snapshot) {
        return snapshot.artworkKey;
    }

    static PlaybackState state(int code, long position, long updatedAt, float speed) {
        return new PlaybackState(code, position, updatedAt, speed, ACTIONS);
    }

    /** A session with a state and a title, added to the manager's list. */
    static MediaController session(String packageName, int code, long position, String title) {
        MediaController controller = new MediaController(packageName);
        controller.state = state(code, position, 0, code == 3 ? 1f : 0f);
        controller.metadata = new MediaMetadata();
        controller.metadata.values.put(MediaMetadata.METADATA_KEY_TITLE, title);
        controller.info = new MediaController.PlaybackInfo();
        controller.info.attributes = new AudioAttributes();
        MediaSessionManager.sessions.add(controller);
        return controller;
    }

    /** The manager, the clocks and the wake of one test, all new. */
    static AndroidPlatform fresh(Pokes pokes) throws Exception {
        MediaSessionManager.reset();
        SystemClock.uptime = 1000;
        SystemClock.elapsed = 1000;
        return new AndroidPlatform(pokes.wake);
    }

    public static void main(String[] args) throws Exception {
        start();
        choice();
        fields();
        callbacks();
        watching();
        artwork();
        dispatch();
        failure();
        guards();
        transitions();
        transitionsInOneRead();
        firstSight();
        pictureCache();
        pictureExactness();
        pictureBounds();
        ended();
        unknownPosition();
        Check.pass("GlueTest");
    }

    /** The manager gets its service once, and both listeners are registered. */
    private static void start() throws Exception {
        int before = MediaFrameworkPlatformInitializer.initialised;
        Pokes pokes = new Pokes();
        fresh(pokes);
        Check.equal(before + 1, MediaFrameworkPlatformInitializer.initialised, "the media service is set once");
        Check.isTrue(MediaSessionManager.activeListener != null, "the list of sessions is listened to");
        Check.isTrue(MediaSessionManager.keyListener != null, "and so is the media key session");
        MediaSessionManager.activeListener.onActiveSessionsChanged(MediaSessionManager.sessions);
        MediaSessionManager.keyListener.onMediaKeyEventSessionChanged(ONE, null);
        Check.equal(2, pokes.count, "each of them wakes the tool");
    }

    /** The media key session, else the playing session that changed last; a session with no valid package never. */
    private static void choice() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        Check.equal(null, platform.read(), "no session, no snapshot");
        session(ONE, 2, 0, "Paused");
        Check.equal(null, platform.read(), "a paused session is not chosen");
        MediaController key = session(TWO, 2, 0, "Key");
        MediaSessionManager.mediaKey = key.token;
        Check.equal(TWO, platform.read().packageName, "the media key session is chosen, paused or not");
        MediaSessionManager.mediaKey = null;
        SystemClock.uptime = 2000;
        MediaController playing = session("org.example.three", 3, 0, "Playing");
        Check.equal("org.example.three", platform.read().packageName, "else the playing session");
        SystemClock.uptime = 3000;
        MediaController later = session("org.example.four", 3, 0, "Later");
        Check.equal("org.example.four", platform.read().packageName, "that changed last");
        MediaSessionManager.sessions.remove(later);
        Check.equal("org.example.three", platform.read().packageName, "and when it goes, the one before");
        MediaSessionManager.sessions.remove(playing);
        MediaController invalid = session("not a package", 3, 0, "Invalid");
        MediaSessionManager.mediaKey = invalid.token;
        Check.equal(null, platform.read(), "a session with no valid package name is never chosen");
    }

    /** What a snapshot says: the state, the text with its fallbacks, the numbers and the position carried on. */
    private static void fields() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController controller = session(ONE, 3, 5000, "");
        controller.state = state(3, 5000, 1000, 1f);
        MediaMetadata metadata = controller.metadata;
        metadata.values.put(MediaMetadata.METADATA_KEY_TITLE, "");
        metadata.values.put(MediaMetadata.METADATA_KEY_DISPLAY_TITLE, "Display title");
        metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM_ARTIST, "Album artist");
        metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM, "Album");
        metadata.values.put(MediaMetadata.METADATA_KEY_DURATION, 200_000L);
        controller.info.type = 2;
        controller.info.attributes.usage = 1;
        controller.info.attributes.contentType = 2;
        SystemClock.elapsed = 3000;
        Snapshot snapshot = platform.read();
        Check.equal(ONE, snapshot.packageName, "package");
        Check.equal(3, snapshot.state, "state");
        Check.equal(7000L, snapshot.positionMs, "the position is carried from its update time to now");
        Check.equal(1f, snapshot.speed, "speed");
        Check.equal(ACTIONS, snapshot.actions, "actions");
        Check.equal(200_000L, snapshot.durationMs, "duration");
        Check.equal(2, snapshot.playbackType, "playback type");
        Check.equal(1, snapshot.usage, "usage");
        Check.equal(2, snapshot.contentType, "content type");
        Check.equal("Display title", new String(snapshot.title, java.nio.charset.StandardCharsets.UTF_8),
                "an empty title falls back to the display title");
        Check.equal("Album artist", new String(snapshot.artist, java.nio.charset.StandardCharsets.UTF_8),
                "no artist falls back to the album artist");
        Check.equal("Album", new String(snapshot.album, java.nio.charset.StandardCharsets.UTF_8), "album");
        Check.isTrue(snapshot.handle == controller, "the snapshot can reach its session");
        // No state: state 0, position unknown; no metadata or info: nothing said.
        MediaController bare = new MediaController(TWO);
        MediaSessionManager.sessions.clear();
        MediaSessionManager.sessions.add(bare);
        MediaSessionManager.mediaKey = bare.token;
        Snapshot empty = platform.read();
        Check.equal(0, empty.state, "no state is state 0");
        Check.equal(-1L, empty.positionMs, "and no position");
        Check.equal(-1L, empty.durationMs, "and no duration");
        Check.equal(0, empty.title.length, "and no title");
        Check.equal(0, empty.playbackType, "and no playback type");
    }

    /** Every change a session makes reaches the tool as a callback. */
    private static void callbacks() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController controller = session(ONE, 3, 0, "One");
        platform.read();
        Check.equal(1, controller.callbacks.size(), "the session is watched once it is read");
        MediaController.Callback callback = controller.callbacks.get(0);
        callback.onPlaybackStateChanged(null);
        callback.onMetadataChanged(null);
        callback.onAudioInfoChanged(null);
        callback.onSessionDestroyed();
        Check.equal(4, pokes.count, "its state, metadata, audio info and end each wake the tool");
        platform.read();
        Check.equal(1, controller.callbacks.size(), "and it is not watched twice");
    }

    /** A session is watched before it is read, and let go when it ends. */
    private static void watching() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController one = session(ONE, 3, 0, "One");
        MediaController two = session(TWO, 2, 0, "Two");
        platform.read();
        Check.equal(1, one.callbacks.size(), "the first is watched");
        Check.equal(1, two.callbacks.size(), "and the second, though it is not chosen");
        MediaSessionManager.sessions.remove(two);
        platform.read();
        Check.equal(0, two.callbacks.size(), "a session that has gone is let go");
        Check.equal(1, one.callbacks.size(), "and the other is kept");
    }

    /** The picture is the first of the three keys that has one, and a picture in graphics memory has no pixels. */
    private static void artwork() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController controller = session(ONE, 3, 0, "One");
        Bitmap display = new Bitmap(4, 4);
        Bitmap art = new Bitmap(8, 8);
        controller.metadata.values.put(MediaMetadata.METADATA_KEY_DISPLAY_ICON, display);
        Check.isTrue(handleOf(platform.read()) == display, "the display icon is a picture");
        controller.metadata.values.put(MediaMetadata.METADATA_KEY_ART, art);
        Check.isTrue(handleOf(platform.read()) == art, "art comes before it");
        Bitmap album = new Bitmap(16, 16);
        album.colour = (x, y) -> 0xFF102030;
        controller.metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM_ART, album);
        Snapshot snapshot = platform.read();
        Check.isTrue(handleOf(snapshot) == album, "and the album art before that");
        PixelSource source = platform.loadArtwork(snapshot.artworkKey);
        Check.equal(16, source.width(), "the source has the picture's width");
        Check.equal(16, source.height(), "and height");
        int[] row = new int[16];
        source.readRow(3, row);
        Check.equal(0xFF102030, row[5], "and its pixels");
        album.config = Bitmap.Config.HARDWARE;
        Check.equal(null, platform.loadArtwork(platform.read().artworkKey), "a picture in graphics memory is no picture");
    }

    /** Each operation is the session's own transport control. */
    private static void dispatch() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController controller = session(ONE, 3, 0, "One");
        Snapshot snapshot = platform.read();
        int[] ops = {Protocol.OP_PLAY, Protocol.OP_PAUSE, Protocol.OP_NEXT, Protocol.OP_PREVIOUS, Protocol.OP_SEEK,
            Protocol.OP_SKIP_FORWARD, Protocol.OP_SKIP_BACKWARD, Protocol.OP_STOP};
        for (int op : ops) {
            Check.equal(Protocol.STATUS_SENT, platform.dispatch(snapshot, op, 4242), "op " + op + " is sent");
        }
        Check.equal(Arrays.asList("play", "pause", "skipToNext", "skipToPrevious", "seekTo 4242", "fastForward",
                "rewind", "stop"), controller.controls.calls, "each to its transport control");
        Check.equal(Protocol.STATUS_FAILED, platform.dispatch(snapshot, Protocol.OP_TOGGLE, 0),
                "the toggle is the bridge's to turn into play or pause");
    }

    /** A manager that cannot list its sessions is the caller's failure. */
    private static void failure() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        session(ONE, 3, 0, "One");
        MediaSessionManager.listProblem = new IllegalStateException("the media service is gone");
        Check.throwsA(IllegalStateException.class, platform::read, "a listing that fails is the caller's");
    }

    /**
     * A session is an application's, and so is each thing it hands over: a field that cannot be read is absent, a session
     * that cannot be read is skipped, and neither is a failure of the platform that ends the tool.
     */
    private static void guards() throws Exception {
        RuntimeException unreadable = new IllegalStateException("a value that cannot be unparcelled");
        // A field that throws is absent; the next key that has the field is read.
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController controller = session(ONE, 3, 0, "One");
        MediaMetadata metadata = controller.metadata;
        metadata.values.put(MediaMetadata.METADATA_KEY_DISPLAY_TITLE, "Display title");
        metadata.values.put(MediaMetadata.METADATA_KEY_ARTIST, "Artist");
        metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM_ARTIST, "Album artist");
        metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM, "Album");
        metadata.values.put(MediaMetadata.METADATA_KEY_DURATION, 90_000L);
        metadata.values.put(MediaMetadata.METADATA_KEY_ART, new Bitmap(2, 2));
        metadata.problems.put(MediaMetadata.METADATA_KEY_TITLE, unreadable);
        Snapshot snapshot = platform.read();
        Check.equal("Display title", text(snapshot.title), "a title that cannot be read is absent, and the display title is read");
        metadata.problems.put(MediaMetadata.METADATA_KEY_DISPLAY_TITLE, unreadable);
        metadata.problems.put(MediaMetadata.METADATA_KEY_ARTIST, unreadable);
        metadata.problems.put(MediaMetadata.METADATA_KEY_ALBUM, unreadable);
        metadata.problems.put(MediaMetadata.METADATA_KEY_DURATION, unreadable);
        metadata.problems.put(MediaMetadata.METADATA_KEY_ART, unreadable);
        snapshot = platform.read();
        Check.equal("", text(snapshot.title), "no title can be read: none");
        Check.equal("Album artist", text(snapshot.artist), "an artist that cannot be read gives way to the album artist");
        Check.equal("", text(snapshot.album), "an album that cannot be read is none");
        Check.equal(-1L, snapshot.durationMs, "and a duration");
        Check.equal(null, snapshot.artworkKey, "and a picture");
        Check.equal(ONE, snapshot.packageName, "the session is still reported");
        // Its metadata, or its playback info, as a whole.
        controller.metadataProblem = unreadable;
        controller.infoProblem = unreadable;
        snapshot = platform.read();
        Check.equal(ONE, snapshot.packageName, "a session whose metadata and info cannot be read is still reported");
        Check.equal("", text(snapshot.title), "with no text");
        Check.equal(0, snapshot.playbackType, "and no playback type");
        Check.equal(3, snapshot.state, "but its state");
        // A session that cannot be read at all is skipped, whatever the way.
        for (int way = 0; way < 3; way++) {
            AndroidPlatform skipping = fresh(new Pokes());
            MediaController broken = session(ONE, 3, 0, "Broken");
            MediaController good = session(TWO, 3, 0, "Good");
            SystemClock.uptime = 2000;
            MediaSessionManager.mediaKey = broken.token;
            if (way == 0) {
                broken.stateProblem = unreadable;
            } else if (way == 1) {
                broken.packageProblem = unreadable;
            } else {
                broken.token = null;
            }
            Check.equal(TWO, skipping.read().packageName, "a session that cannot be read (" + way + ") is skipped");
            MediaSessionManager.sessions.remove(good);
            Check.equal(null, skipping.read(), "and with no other there is none (" + way + ")");
        }
        // The tool goes on: reads that skip a session are not failures, however many there are.
        AndroidPlatform enduring = fresh(new Pokes());
        MediaController failing = session(ONE, 3, 0, "Failing");
        failing.stateProblem = unreadable;
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = new Bridge(enduring, sink, 1, () -> 0);
        for (int step = 0; step < 4 * Bridge.MAX_READ_FAILURES; step++) {
            bridge.poke();
            bridge.step(step * 1000L);
        }
        Check.equal(2, sink.frames.size(), "a session that cannot be read ends nothing: HELLO and one NOW");
        Check.equal("0", sink.decoded(1).get("present"), "which says that no session qualifies");
    }

    /**
     * With no media key session the one that plays and changed last is chosen, and a change is when the platform said
     * it happened: a session that paused and played again between two reads changed after the one that began to play
     * between them, though a read finds it playing as it found it.
     */
    private static void transitions() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController a = session(ONE, 3, 0, "A");
        Check.equal(ONE, platform.read().packageName, "the one that plays");
        SystemClock.uptime = 2000;
        MediaController b = session(TWO, 3, 0, "B");
        Check.equal(TWO, platform.read().packageName, "the one that began to play after it");
        SystemClock.uptime = 3000;
        a.state = state(2, 0, 0, 0f);
        a.callbacks.get(0).onPlaybackStateChanged(a.state);
        SystemClock.uptime = 4000;
        a.state = state(3, 0, 0, 1f);
        a.callbacks.get(0).onPlaybackStateChanged(a.state);
        SystemClock.uptime = 5000;
        Check.equal(ONE, platform.read().packageName, "the one that paused and played again, between two reads, changed last");
        SystemClock.uptime = 6000;
        b.state = state(3, 1000, 0, 1f);
        b.callbacks.get(0).onPlaybackStateChanged(b.state);
        Check.equal(ONE, platform.read().packageName, "a state that stays is no change: a new position is not");
        Check.equal(3, pokes.count, "and each callback wakes the tool");
    }

    /**
     * Two sessions change between two reads and the tool reads before either callback has run: the read stamps both at one
     * time, and which of them changed last is told by the order in which their callbacks arrive, not by the order in which
     * the platform lists them.
     */
    private static void transitionsInOneRead() throws Exception {
        for (int lastIsSecond = 0; lastIsSecond < 2; lastIsSecond++) {
            Pokes pokes = new Pokes();
            AndroidPlatform platform = fresh(pokes);
            MediaController a = session(ONE, 6, 0, "A");
            MediaController b = session(TWO, 6, 0, "B");
            Check.equal(ONE, platform.read().packageName, "both are buffering, and the one listed first is chosen");
            a.state = state(3, 0, 0, 1f);
            b.state = state(3, 0, 0, 1f);
            SystemClock.uptime = 3000;
            platform.read();
            MediaController first = lastIsSecond == 1 ? a : b;
            MediaController last = lastIsSecond == 1 ? b : a;
            SystemClock.uptime = 3002;
            first.callbacks.get(0).onPlaybackStateChanged(first.state);
            last.callbacks.get(0).onPlaybackStateChanged(last.state);
            Check.equal(lastIsSecond == 1 ? TWO : ONE, platform.read().packageName,
                    "the session whose callback came last changed last, whichever is listed first");
            // A callback that carries no change of state (a new position) does not make a session newer.
            SystemClock.uptime = 4000;
            first.callbacks.get(0).onPlaybackStateChanged(state(3, 5000, 0, 1f));
            Check.equal(lastIsSecond == 1 ? TWO : ONE, platform.read().packageName, "and a position that moves is no change");
        }
    }

    /**
     * Sessions that a read sees for the first time stand at one time and no callback has told of them: the one listed first is
     * chosen, and a callback that carries no change of state does not make another of them newer.
     */
    private static void firstSight() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController a = session(ONE, 3, 0, "A");
        MediaController b = session(TWO, 3, 0, "B");
        Check.equal(ONE, platform.read().packageName, "two sessions first seen together: the one listed first");
        b.callbacks.get(0).onPlaybackStateChanged(state(3, 5000, 0, 1f));
        Check.equal(ONE, platform.read().packageName, "a position that moves in the other does not make it newer");
    }

    /**
     * Every read of a session's metadata gives new Bitmaps. The picture is named by what it holds, so an update of the
     * state that leaves the picture alone does not convert it again; a picture that changed, and a track that changed
     * with a picture that did not, are converted.
     */
    private static void pictureCache() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController controller = session(ONE, 3, 0, "One");
        java.util.List<Bitmap> made = new java.util.ArrayList<>();
        int[] colour = {0xFF336699};
        String[] title = {"One"};
        controller.metadataSource = () -> {
            MediaMetadata metadata = new MediaMetadata();
            metadata.values.put(MediaMetadata.METADATA_KEY_TITLE, title[0]);
            Bitmap bitmap = new Bitmap(600, 400);
            int argb = colour[0];
            bitmap.colour = (x, y) -> argb + (x / 40 + y / 40) % 7;
            metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM_ART, bitmap);
            made.add(bitmap);
            return metadata;
        };
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = new Bridge(platform, sink, 1, () -> 0);
        bridge.step(0);
        Check.equal(java.util.Arrays.asList(Protocol.HELLO, Protocol.ARTWORK, Protocol.NOW), sink.types(), "the picture goes out");
        sink.clear();
        long converted = rowsRead(made);
        Check.isTrue(converted >= 400, "it was read for its conversion: " + converted);
        for (int update = 1; update <= 6; update++) {
            controller.state = state(3, update * 1000L, 0, 1f);
            bridge.poke();
            bridge.step(update * 1000L);
        }
        Check.equal(converted, rowsRead(made), "six updates of the state, with a new Bitmap each, read no row of the picture again");
        Check.equal(7, made.size(), "though the metadata was read each time");
        colour[0] = 0xFF994411;
        bridge.poke();
        bridge.step(8000);
        Check.equal(java.util.Arrays.asList(Protocol.ARTWORK, Protocol.NOW), sink.types(), "a picture that changed is sent");
        sink.clear();
        long afterChange = rowsRead(made);
        Check.isTrue(afterChange > converted, "after it was converted");
        title[0] = "Two";
        bridge.poke();
        bridge.step(9500);
        Check.equal(afterChange, rowsRead(made), "a track that changed with the very same picture does not convert it again");
        Check.equal(java.util.Arrays.asList(Protocol.NOW), sink.types(), "and sends no picture, for it is the same");
    }

    /** A 17 by 17 picture, and pixel (15, 15) of it, which a grid of 16 by 16 samples of it does not take. */
    private static Bitmap revision(boolean changed) {
        Bitmap bitmap = new Bitmap(17, 17);
        bitmap.colour = (x, y) -> changed && x == 15 && y == 15 ? 0xFFFFFFFF : 0xFF336699 + (x + y) % 5;
        return bitmap;
    }

    /**
     * A picture is the one before only when it is the same in every pixel: a picture that differs in one pixel, wherever it
     * is, is another picture, and is sent, whatever the track and the size say; and that holds for a second session as for
     * the first, which never inherits the picture of another that is not exactly its own.
     */
    private static void pictureExactness() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController controller = session(ONE, 3, 0, "Song");
        boolean[] changed = {false};
        controller.metadataSource = () -> {
            MediaMetadata metadata = new MediaMetadata();
            metadata.values.put(MediaMetadata.METADATA_KEY_TITLE, "Song");
            metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM_ART, revision(changed[0]));
            return metadata;
        };
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = new Bridge(platform, sink, 1, () -> 0);
        bridge.step(0);
        Check.equal(Arrays.asList(Protocol.HELLO, Protocol.ARTWORK, Protocol.NOW), sink.types(), "the picture goes out");
        String first = sink.decoded(1).get("id");
        sink.clear();
        bridge.poke();
        bridge.step(2000);
        Check.equal(Arrays.asList(), sink.types(), "a read of the same picture sends nothing");
        changed[0] = true;
        bridge.poke();
        bridge.step(4000);
        Check.equal(Arrays.asList(Protocol.ARTWORK, Protocol.NOW), sink.types(),
                "a picture that differs in one pixel outside any grid is sent");
        Check.isTrue(!first.equals(sink.decoded(0).get("id")), "by another id");
        Check.equal(sink.decoded(0).get("id"), sink.decoded(1).get("artwork"), "which its NOW names");
        sink.clear();

        // The media key session moves to another application, whose track has the same text and whose picture differs
        // in that pixel: it is not shown the picture of the first.
        MediaSessionManager.sessions.remove(controller);
        MediaController second = session(TWO, 3, 0, "Song");
        second.metadataSource = () -> {
            MediaMetadata metadata = new MediaMetadata();
            metadata.values.put(MediaMetadata.METADATA_KEY_TITLE, "Song");
            metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM_ART, revision(false));
            return metadata;
        };
        MediaSessionManager.mediaKey = second.token;
        bridge.poke();
        bridge.step(6000);
        Check.equal(Arrays.asList(Protocol.ARTWORK, Protocol.NOW), sink.types(), "another session's picture is its own");
        Check.equal(TWO, sink.decoded(1).get("package"), "the NOW is of the session that changed");
    }

    /** What a picture's size says is judged before any pixel of it is read: nothing is read of a picture that is refused. */
    private static void pictureBounds() throws Exception {
        for (int[] size : new int[][] {{4097, 1}, {1, 4097}, {3000, 3000}, {4096, 1025}}) {
            Pokes pokes = new Pokes();
            AndroidPlatform platform = fresh(pokes);
            MediaController controller = session(ONE, 3, 0, "Song");
            Bitmap huge = new Bitmap(size[0], size[1]);
            controller.metadata.values.put(MediaMetadata.METADATA_KEY_ALBUM_ART, huge);
            Fakes.Sink sink = new Fakes.Sink();
            Bridge bridge = new Bridge(platform, sink, 1, () -> 0);
            bridge.step(0);
            Check.equal(Arrays.asList(Protocol.HELLO, Protocol.NOW), sink.types(), "no picture of " + size[0] + " by " + size[1]);
            Check.equal(0, huge.pixelReads + huge.rowReads + huge.comparisons,
                    "and no pixel of it read or compared: " + size[0] + " by " + size[1]);
            bridge.poke();
            bridge.step(2000);
            Check.equal(0, huge.pixelReads + huge.rowReads + huge.comparisons, "not by a second read of it either");
        }
    }

    /** A session that ends between the choice and the snapshot is not published, present with state 0: the next one is. */
    private static void ended() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        session(TWO, 3, 0, "Other");
        Check.equal(TWO, platform.read().packageName, "the one that plays");
        SystemClock.uptime = 2000;
        MediaController gone = session(ONE, 3, 0, "Gone");
        PlaybackState playing = state(3, 0, 0, 1f);
        gone.stateScript = read -> read <= 1 ? playing : null;
        Snapshot snapshot = platform.read();
        Check.equal(TWO, snapshot.packageName, "a session that ended after it was chosen gives way to the one before it");
        MediaSessionManager.sessions.remove(MediaSessionManager.sessions.get(0));
        gone.stateReads = 0;
        Check.equal(null, platform.read(), "and with none before it, none: not a session present with state 0");
        // A session that never had a state is still there, with state 0, when it is the media key session.
        MediaController bare = new MediaController("org.example.bare");
        MediaSessionManager.sessions.add(bare);
        MediaSessionManager.mediaKey = bare.token;
        Check.equal(0, platform.read().state, "a session with no state at all is state 0");
    }

    /**
     * The platform projects the position of a playing session from its update time, an unknown position among them
     * (-1 and a second of playing is 999). What the callback carries is the session's own: a session that says its
     * position is unknown is reported so, until it says another.
     */
    private static void unknownPosition() throws Exception {
        Pokes pokes = new Pokes();
        AndroidPlatform platform = fresh(pokes);
        MediaController controller = session(ONE, 3, 0, "Live");
        SystemClock.elapsed = 5000;
        controller.state = state(3, 999, 5000, 1f);
        Check.equal(999L, platform.read().positionMs, "before the session has said anything, what the platform says");
        controller.callbacks.get(0).onPlaybackStateChanged(state(3, -1, 4000, 1f));
        SystemClock.elapsed = 6000;
        controller.state = state(3, 1999, 6000, 1f);
        Check.equal(-1L, platform.read().positionMs, "a session that said its position is unknown is reported so");
        SystemClock.elapsed = 9000;
        controller.state = state(3, 4999, 9000, 1f);
        Check.equal(-1L, platform.read().positionMs, "for as long as it does not say another");
        controller.callbacks.get(0).onPlaybackStateChanged(state(3, 30_000, 9500, 1f));
        controller.state = state(3, 30_000, 9500, 1f);
        SystemClock.elapsed = 10_500;
        Check.equal(31_000L, platform.read().positionMs, "and a position it says is carried on from its update");
    }

    private static long rowsRead(java.util.List<Bitmap> bitmaps) {
        long rows = 0;
        for (Bitmap bitmap : bitmaps) {
            rows += bitmap.rowReads;
        }
        return rows;
    }
}
