// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.io.IOException;
import java.util.Arrays;
import java.util.Map;

/** The bridge's machine, driven by a script: pacing, change detection, artwork, commands and failures. */
public final class BridgeTest {
    private BridgeTest() {}

    private static final int HELLO = Protocol.HELLO;
    private static final int NOW = Protocol.NOW;
    private static final int ARTWORK = Protocol.ARTWORK;
    private static final int RESULT = Protocol.RESULT;

    private static Bridge bridge(Fakes.Platform platform, Fakes.Sink sink) {
        return new Bridge(platform, sink, 1, () -> 0);
    }

    private static Command command(long id, int op, long argument, String packageName) {
        return new Command(id, op, argument, packageName);
    }

    /** The platform changed and called back: the bridge reads it again, and what that writes is dropped. */
    private static void refresh(Bridge bridge, Fakes.Sink sink, long at) throws Exception {
        bridge.poke();
        bridge.step(at);
        sink.clear();
    }

    public static void main(String[] args) throws Exception {
        start();
        pacing();
        changes();
        absence();
        artwork();
        artworkBudget();
        pictureIdentity();
        pictureExactness();
        artworkFailures();
        commands();
        commandRate();
        toggleTwice();
        nowTimesAtTheSink();
        pictureTimesAtTheSink();
        dispatchTimesAtTheSession();
        positionAtThePublication();
        positionAnchorBeforeTheRead();
        positionAtTheEnd();
        failures();
        Check.pass("BridgeTest");
    }

    /** HELLO, then the first NOW at once, with the whole state; then nothing until something changes. */
    private static void start() throws Exception {
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.snapshot(3, 1000, "One");
        long next = bridge.step(0);
        Check.equal(Arrays.asList(HELLO, NOW), sink.types(), "HELLO, then NOW");
        Map<String, String> hello = sink.decoded(0);
        Check.equal("1", hello.get("version"), "HELLO names the version");
        Map<String, String> now = sink.decoded(1);
        Check.equal("0", now.get("serial"), "the first serial is 0");
        Check.equal("1", now.get("present"), "present");
        Check.equal(Fakes.PACKAGE, now.get("package"), "package");
        Check.equal("3", now.get("state"), "state");
        Check.equal("1000", now.get("position"), "position as read");
        Check.equal("200000", now.get("duration"), "duration");
        Check.equal("0", now.get("artwork"), "no artwork");
        Check.equal(Bridge.NEVER, next, "a playing session sets no timer: its changes call back");
        Check.equal(1, platform.reads, "one read");
        Check.equal(Bridge.NEVER, bridge.step(1), "nothing is due");
        Check.equal(1, sink.frames.size() - 1, "nothing more was written");

        // Nor does a session that is not playing: a silent guest is not woken for this.
        Fakes.Platform quiet = new Fakes.Platform();
        Fakes.Sink quietSink = new Fakes.Sink();
        Bridge quietBridge = bridge(quiet, quietSink);
        quiet.current = Fakes.snapshot(2, 1000, "One");
        Check.equal(Bridge.NEVER, quietBridge.step(0), "a paused session sets no timer");
        // No session at the start: HELLO, then NOW with present 0.
        Fakes.Platform empty = new Fakes.Platform();
        Fakes.Sink emptySink = new Fakes.Sink();
        Check.equal(Bridge.NEVER, bridge(empty, emptySink).step(0), "no session sets no timer");
        Check.equal("0", emptySink.decoded(1).get("present"), "NOW says that no session qualifies");
        Check.equal(2, emptySink.frames.size(), "and nothing else");
    }

    /** At most one read and one NOW every 250 ms, whatever the number of pokes. */
    private static void pacing() throws Exception {
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.snapshot(2, 0, "T0");
        bridge.step(0);
        sink.clear();
        // A burst of changes: the platform changes the title every 5 ms for 3 seconds, and calls back every time.
        long wake = Bridge.NEVER;
        long lastSend = -1000;
        int sends = 0;
        for (long t = 5; t <= 3000; t += 5) {
            platform.current = Fakes.snapshot(2, 0, "T" + t);
            bridge.poke();
            int before = sink.frames.size();
            wake = bridge.step(t);
            while (wake <= t) {
                wake = bridge.step(t);
            }
            if (sink.frames.size() > before) {
                sends++;
                Check.isTrue(t - lastSend >= 250, "two NOW are at least 250 ms apart: " + lastSend + " and " + t);
                lastSend = t;
            }
        }
        Check.isTrue(sends >= 11 && sends <= 12, "about four a second over 3 seconds: " + sends);
        Check.isTrue(platform.reads <= 14, "and about four reads a second: " + platform.reads);
        // The change that came too soon is not lost: it goes out when the interval is over.
        Fakes.Platform trailing = new Fakes.Platform();
        Fakes.Sink trailingSink = new Fakes.Sink();
        Bridge trailingBridge = bridge(trailing, trailingSink);
        trailing.current = Fakes.snapshot(2, 0, "a");
        trailingBridge.step(0);
        trailingSink.clear();
        trailing.current = Fakes.snapshot(2, 0, "b");
        trailingBridge.poke();
        Check.equal(250L, trailingBridge.step(100), "a poke after 100 ms waits until 250");
        Check.equal(0, trailingSink.frames.size(), "and writes nothing yet");
        trailing.current = Fakes.snapshot(2, 0, "c");
        Check.equal(250L, trailingBridge.step(200), "still 250");
        trailingBridge.step(250);
        Check.equal(1, trailingSink.frames.size(), "at 250 one NOW goes out");
        Check.equal("63", trailingSink.decoded(0).get("title"), "with the latest title (c)");
        Check.equal("1", trailingSink.decoded(0).get("serial"), "and the next serial");
    }

    /** A NOW only when the host learns something; the position only when it jumped. */
    private static void changes() throws Exception {
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.snapshot(3, 10_000, "Song");
        bridge.step(0);
        sink.clear();
        // The playback goes on as it said: no NOW at 5 s, 10 s, 15 s (a poke each time).
        long time = 0;
        for (int i = 1; i <= 3; i++) {
            time = i * 5000;
            platform.current = Fakes.snapshot(3, 10_000 + time, "Song");
            bridge.poke();
            bridge.step(time);
        }
        Check.equal(0, sink.frames.size(), "a position that is where it was said to be is no change");
        platform.current = Fakes.snapshot(3, 10_000 + time + 1900, "Song");
        bridge.poke();
        bridge.step(time + 300);
        Check.equal(0, sink.frames.size(), "a drift under 2 s is no change");
        platform.current = Fakes.snapshot(3, 60_000, "Song");
        bridge.poke();
        bridge.step(time + 700);
        Check.equal(1, sink.frames.size(), "a seek is a change");
        Check.equal("60000", sink.decoded(0).get("position"), "with the position it went to");
        sink.clear();
        // Paused: the position does not move, so any move is a seek.
        platform.current = Fakes.snapshot(2, 60_000, "Song");
        bridge.poke();
        bridge.step(time + 1000);
        Check.equal(1, sink.frames.size(), "the state is a change");
        platform.current = Fakes.snapshot(2, 60_000, "Song");
        bridge.poke();
        bridge.step(time + 10_000);
        platform.current = Fakes.snapshot(2, 63_000, "Song");
        bridge.poke();
        bridge.step(time + 11_000);
        Check.equal(2, sink.frames.size(), "a paused position that moved by 3 s is a seek");
        sink.clear();
        // Position known and unknown are a change; unknown to unknown is not.
        platform.current = Fakes.snapshot(2, -1, "Song");
        bridge.poke();
        bridge.step(time + 12_000);
        Check.equal(1, sink.frames.size(), "a position that became unknown");
        platform.current = Fakes.snapshot(2, -1, "Song");
        bridge.poke();
        bridge.step(time + 13_000);
        Check.equal(1, sink.frames.size(), "unknown twice is no change");
        // Every other field is a change.
        Snapshot base = Fakes.snapshot(2, -1, "Song");
        Snapshot[] others = {
            Fakes.snapshot(2, -1, "Other"),
            new Snapshot("org.example.other", 2, -1, 0f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "Artist", "Album", 200000, null, "h"),
            new Snapshot(Fakes.PACKAGE, 2, -1, 0f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "Another", "Album", 200000, null, "h"),
            new Snapshot(Fakes.PACKAGE, 2, -1, 0f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "Artist", "Elsewhere", 200000, null, "h"),
            new Snapshot(Fakes.PACKAGE, 2, -1, 0f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "Artist", "Album", 200001, null, "h"),
            new Snapshot(Fakes.PACKAGE, 2, -1, 0f, Fakes.ALL_ACTIONS & ~8L, 1, 2, 1, "Song", "Artist", "Album", 200000, null, "h"),
            new Snapshot(Fakes.PACKAGE, 2, -1, 0f, Fakes.ALL_ACTIONS, 0, 2, 1, "Song", "Artist", "Album", 200000, null, "h"),
            new Snapshot(Fakes.PACKAGE, 2, -1, 0f, Fakes.ALL_ACTIONS, 1, 3, 1, "Song", "Artist", "Album", 200000, null, "h"),
            new Snapshot(Fakes.PACKAGE, 2, -1, 0f, Fakes.ALL_ACTIONS, 1, 2, 2, "Song", "Artist", "Album", 200000, null, "h"),
            new Snapshot(Fakes.PACKAGE, 2, -1, 0.5f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "Artist", "Album", 200000, null, "h"),
            new Snapshot(Fakes.PACKAGE, 6, -1, 0f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "Artist", "Album", 200000, null, "h"),
        };
        Fakes.Platform each = new Fakes.Platform();
        long when = 0;
        for (int i = 0; i < others.length; i++) {
            Fakes.Sink eachSink = new Fakes.Sink();
            Bridge eachBridge = bridge(each, eachSink);
            each.current = base;
            eachBridge.step(when);
            eachSink.clear();
            each.current = others[i];
            eachBridge.poke();
            eachBridge.step(when + 250);
            Check.equal(1, eachSink.frames.size(), "a change of field " + i + " is sent");
            when += 1000;
        }
    }

    /** A session that goes is one NOW with present 0, and no more until another comes. */
    private static void absence() throws Exception {
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.snapshot(3, 0, "Song");
        bridge.step(0);
        sink.clear();
        platform.current = null;
        bridge.poke();
        bridge.step(300);
        Check.equal(1, sink.frames.size(), "the end of the session is sent");
        Check.equal("0", sink.decoded(0).get("present"), "as no session");
        Check.equal("1", sink.decoded(0).get("serial"), "with the next serial");
        bridge.poke();
        bridge.step(600);
        Check.equal(1, sink.frames.size(), "once");
        platform.current = Fakes.snapshot(3, 0, "Song");
        bridge.poke();
        bridge.step(900);
        Check.equal(2, sink.frames.size(), "a new session is sent again, even if it is the same");
        Check.equal("1", sink.decoded(1).get("present"), "present");
    }

    private static Fakes.Platform artworkPlatform(Object... keys) {
        Fakes.Platform platform = new Fakes.Platform();
        for (int i = 0; i < keys.length; i++) {
            platform.pictures.put(keys[i], Fakes.solid(8, 8, 0xFF000000 | (i + 1) * 0x101010));
        }
        return platform;
    }

    /** An ARTWORK comes right before the NOW that names it, once per picture, and never read twice. */
    private static void artwork() throws Exception {
        Object first = new Object();
        Object second = new Object();
        Fakes.Platform platform = artworkPlatform(first, second);
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song"), first);
        bridge.step(0);
        Check.equal(Arrays.asList(HELLO, ARTWORK, NOW), sink.types(), "HELLO, ARTWORK, NOW");
        Map<String, String> art = sink.decoded(1);
        Check.equal("8", art.get("width"), "the picture's width");
        Check.equal(art.get("id"), sink.decoded(2).get("artwork"), "the NOW names the ARTWORK's id");
        sink.clear();
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 2"), first);
        bridge.poke();
        bridge.step(300);
        Check.equal(Arrays.asList(NOW), sink.types(), "the same picture is not sent again");
        Check.equal(art.get("id"), sink.decoded(0).get("artwork"), "and the NOW names it");
        Check.equal(1, platform.artworkLoads, "and is read once");
        sink.clear();
        // Another picture within a second of the last waits, and the NOW names none until it may go.
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 3"), second);
        bridge.poke();
        long wake = bridge.step(600);
        Check.equal(Arrays.asList(NOW), sink.types(), "a picture that must wait goes without");
        Check.equal("0", sink.decoded(0).get("artwork"), "its NOW names none");
        Check.equal(1000L, wake, "and the bridge asks to be called when the picture may go");
        sink.clear();
        wake = bridge.step(1000);
        Check.equal(Arrays.asList(ARTWORK, NOW), sink.types(), "then the ARTWORK, then the NOW that names it");
        Check.equal(sink.decoded(0).get("id"), sink.decoded(1).get("artwork"), "which is the new picture's id");
        Check.isTrue(!sink.decoded(0).get("id").equals(art.get("id")), "another picture, another id");
        Check.equal(2, platform.artworkLoads, "two pictures were read");
        sink.clear();
        // Back to the first: it is sent again (the host keeps the last only), but not before a second has passed.
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 3"), first);
        bridge.poke();
        bridge.step(1300);
        Check.equal(Arrays.asList(NOW), sink.types(), "a picture sent less than a second ago waits");
        bridge.step(2000);
        Check.equal(Arrays.asList(NOW, ARTWORK, NOW), sink.types(), "and goes after it");
        // No key, no picture; the host keeps the last ARTWORK, and the NOW names none.
        sink.clear();
        platform.current = Fakes.snapshot(3, 0, "Song 3");
        bridge.poke();
        bridge.step(2300);
        Check.equal(Arrays.asList(NOW), sink.types(), "no picture is a NOW");
        Check.equal("0", sink.decoded(0).get("artwork"), "that names none");
        sink.clear();
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 3"), first);
        bridge.poke();
        bridge.step(2600);
        Check.equal(Arrays.asList(NOW), sink.types(), "the picture the host still holds is not sent again");
        Check.equal(art.get("id"), sink.decoded(0).get("artwork"), "its NOW names it");
    }

    /** No more than 4 MiB of pictures in any minute, and one a second. */
    private static void artworkBudget() throws Exception {
        Object[] keys = new Object[6];
        for (int i = 0; i < keys.length; i++) {
            keys[i] = new Object();
        }
        Fakes.Platform platform = new Fakes.Platform();
        for (int i = 0; i < keys.length; i++) {
            platform.pictures.put(keys[i], Fakes.solid(512, 512, 0xFF000000 | (i + 1) * 0x0F0F0F));
        }
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        // A different picture every second for four minutes; the bridge is called every 250 ms.
        java.util.List<Long> times = new java.util.ArrayList<>();
        for (long time = 0; time <= 240_000; time += 250) {
            if (time % 1000 == 0) {
                platform.current = Fakes.withKey(Fakes.snapshot(3, time, "Song " + time), keys[(int) ((time / 1000) % keys.length)]);
                bridge.poke();
            }
            int before = sink.frames.size();
            bridge.step(time);
            for (int i = before; i < sink.frames.size(); i++) {
                if (sink.type(i) == ARTWORK) {
                    Check.equal(Protocol.MAX_ARTWORK_PAYLOAD, sink.frames.get(i).length - 8, "a picture of the largest size");
                    times.add(time);
                }
            }
        }
        Check.isTrue(times.size() >= 10, "pictures went out all the same: " + times.size());
        for (int i = 1; i < times.size(); i++) {
            Check.isTrue(times.get(i) - times.get(i - 1) >= 1000, "a picture at most once a second: " + times.get(i - 1) + ", " + times.get(i));
        }
        for (int i = 0; i < times.size(); i++) {
            long inWindow = 0;
            for (int j = 0; j <= i; j++) {
                if (times.get(j) > times.get(i) - 60_000) {
                    inWindow += Protocol.MAX_ARTWORK_PAYLOAD;
                }
            }
            Check.isTrue(inWindow <= Protocol.ARTWORK_BYTES_PER_MINUTE, "at most 4 MiB of pictures in 60 s at " + times.get(i));
        }
        Check.isTrue(times.get(0) == 0 && times.get(1) == 1000 && times.get(2) == 2000, "the first three go at once, a second apart: " + times);
        Check.equal(60_000L, (long) times.get(3), "the fourth waits until the first leaves the minute: " + times);
    }

    /**
     * Two pictures of one id are two pictures: 0xFF00841A and 0xFF009910 (opaque, 1 by 1) have the same first four bytes
     * of their digest. A NOW that names the id the host holds would show the host the picture it holds, so the second
     * goes by another id, and an ARTWORK is sent for it.
     */
    private static void pictureIdentity() throws Exception {
        Object a = new Object();
        Object b = new Object();
        Fakes.Platform platform = new Fakes.Platform();
        platform.pictures.put(a, Fakes.solid(1, 1, 0xFF00841A));
        platform.pictures.put(b, Fakes.solid(1, 1, 0xFF009910));
        Artwork first = Artwork.from(platform.pictures.get(a));
        Artwork second = Artwork.from(platform.pictures.get(b));
        Check.equal(first.id, second.id, "the two pictures have one id");
        Check.isTrue(!java.util.Arrays.equals(first.digest, second.digest), "and two digests");
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song"), a);
        bridge.step(0);
        Check.equal(Arrays.asList(HELLO, ARTWORK, NOW), sink.types(), "the first picture goes out");
        String held = sink.decoded(1).get("id");
        Check.equal(String.valueOf(first.id), held, "by the id of its digest");
        sink.clear();
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 2"), b);
        bridge.poke();
        bridge.step(2000);
        Check.equal(Arrays.asList(ARTWORK, NOW), sink.types(), "the other picture goes out too");
        String other = sink.decoded(0).get("id");
        Check.isTrue(!other.equals(held), "by an id that the host does not hold: " + other);
        Check.equal(other, sink.decoded(1).get("artwork"), "which its NOW names");
        sink.clear();
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 3"), b);
        bridge.poke();
        bridge.step(2500);
        Check.equal(Arrays.asList(NOW), sink.types(), "the picture that the host holds is not sent again");
        Check.equal(other, sink.decoded(0).get("artwork"), "and its NOW names the id it was sent by");
        sink.clear();
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 4"), a);
        bridge.poke();
        bridge.step(3500);
        Check.equal(Arrays.asList(ARTWORK, NOW), sink.types(), "the first picture again is sent again");
        Check.isTrue(!sink.decoded(0).get("id").equals(other), "by an id other than the one the host holds");
    }

    /**
     * The platform hands a new object with every read of a session's metadata: a picture is the one converted before when it
     * is the same in every pixel, and only then. A picture that differs in a single pixel is converted and sent, and the
     * tool does not read or compare a picture that its size refuses.
     */
    private static void pictureExactness() throws Exception {
        Object a = new Object();
        Object b = new Object();
        Object c = new Object();
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Picture first = Fakes.picture(17, 17, (x, y) -> 0xFF336699 + (x + y) % 5);
        Fakes.Picture same = Fakes.picture(17, 17, (x, y) -> 0xFF336699 + (x + y) % 5);
        Fakes.Picture other = Fakes.picture(17, 17, (x, y) -> x == 15 && y == 15 ? 0xFFFFFFFF : 0xFF336699 + (x + y) % 5);
        platform.pictures.put(a, first);
        platform.pictures.put(b, same);
        platform.pictures.put(c, other);
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song"), a);
        bridge.step(0);
        Check.equal(Arrays.asList(HELLO, ARTWORK, NOW), sink.types(), "the first picture goes out");
        String id = sink.decoded(1).get("id");
        Check.equal(17, first.rows, "after it was converted");
        sink.clear();
        // The same pixels in another object: compared, not converted, not sent again.
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 2"), b);
        bridge.poke();
        bridge.step(300);
        Check.equal(Arrays.asList(NOW), sink.types(), "the same picture in a new object is not sent again");
        Check.equal(id, sink.decoded(0).get("artwork"), "and its NOW names the picture the host holds");
        Check.equal(0, same.rows, "it was not converted");
        Check.equal(1, same.comparisons, "it was compared");
        sink.clear();
        // One pixel that no sample of a grid would take: another picture.
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 3"), c);
        bridge.poke();
        bridge.step(2000);
        Check.equal(Arrays.asList(ARTWORK, NOW), sink.types(), "a picture that differs in one pixel is sent");
        Check.equal(17, other.rows, "after it was converted");
        Check.isTrue(!id.equals(sink.decoded(0).get("id")), "by another id");
        sink.clear();
        // A comparison that the platform cannot make is no match: the picture is converted.
        Object d = new Object();
        Fakes.Picture unknown = Fakes.picture(17, 17, (x, y) -> 0xFF336699 + (x + y) % 5);
        unknown.comparisonThrows = true;
        platform.pictures.put(d, unknown);
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 4"), d);
        bridge.poke();
        bridge.step(4000);
        Check.equal(Arrays.asList(ARTWORK, NOW), sink.types(), "a picture that cannot be compared is converted");
        Check.equal(17, unknown.rows, "so");
        // A picture of another size is another picture: it is not compared.
        Object e = new Object();
        Fakes.Picture smaller = Fakes.picture(16, 16, (x, y) -> 0xFF336699 + (x + y) % 5);
        platform.pictures.put(e, smaller);
        platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 5"), e);
        sink.clear();
        bridge.poke();
        bridge.step(6000);
        Check.equal(0, smaller.comparisons, "a picture of another size is not compared");
        Check.equal(16, smaller.rows, "and is converted");
        // A picture that its size refuses is neither read nor compared, whatever came before it, and nor is a second of the
        // same size.
        long at = 6000;
        for (int[] size : new int[][] {{4097, 1}, {1, 4097}, {3000, 3000}}) {
            for (int copy = 0; copy < 2; copy++) {
                Object key = new Object();
                Fakes.Picture huge = Fakes.picture(size[0], size[1], (x, y) -> 0xFF000000);
                platform.pictures.put(key, huge);
                platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song " + size[0] + " " + copy), key);
                sink.clear();
                bridge.poke();
                bridge.step(at += 1000);
                Check.equal(0, huge.rows + huge.comparisons, "no pixel of a picture of " + size[0] + " by " + size[1]);
                Check.equal("0", sink.decoded(sink.types().indexOf(NOW)).get("artwork"), "no picture is named");
            }
        }
    }

    /**
     * A toggle acts on what the tool last caused as well as on what it last read. The tool reads the platform at most every
     * 250 ms, so a second toggle can come before the read that shows what the first did: two in a row are play, then pause.
     * A command that the session ignores is assumed done only for a moment: then the session's own state decides.
     */
    private static void toggleTwice() throws Exception {
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.snapshot(2, 0, "Song");
        bridge.step(0);
        sink.clear();
        // A session that does what it is told at once.
        platform.afterDispatch = op -> platform.current = Fakes.snapshot(op == Protocol.OP_PLAY ? 3 : 2, 0, "Song");
        bridge.command(command(1, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 10_000);
        bridge.command(command(2, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 10_010);
        Check.equal("[1:0:" + Fakes.PACKAGE + ", 2:0:" + Fakes.PACKAGE + "]", platform.dispatched.toString(),
                "two toggles before a read are play, then pause");
        bridge.command(command(3, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 10_020);
        Check.equal(3, platform.dispatched.size(), "and a third");
        Check.equal("1:0:" + Fakes.PACKAGE, platform.dispatched.get(2), "is play again");
        // Once the tool has read the session, the session's word is the state.
        platform.dispatched.clear();
        refresh(bridge, sink, 11_000);
        bridge.command(command(4, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 11_010);
        Check.equal("[2:0:" + Fakes.PACKAGE + "]", platform.dispatched.toString(), "a playing session that has been read is paused");
        // A session that ignores the command: the next toggle within the moment is the other, after it the read decides.
        platform.afterDispatch = null;
        platform.current = Fakes.snapshot(2, 0, "Song");
        platform.dispatched.clear();
        refresh(bridge, sink, 20_000);
        bridge.command(command(5, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 20_010);
        refresh(bridge, sink, 23_000);
        bridge.command(command(6, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 23_010);
        Check.equal("[1:0:" + Fakes.PACKAGE + ", 1:0:" + Fakes.PACKAGE + "]", platform.dispatched.toString(),
                "a command that the session ignored is not assumed done for long");
        // A read that shows another state than the one the tool asked to change is the session's own word: it paused a
        // playing session, which now buffers (still playing).
        platform.dispatched.clear();
        platform.current = Fakes.snapshot(3, 0, "Song");
        refresh(bridge, sink, 30_000);
        bridge.command(command(7, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 30_010);
        platform.current = Fakes.snapshot(6, 0, "Song");
        refresh(bridge, sink, 30_500);
        bridge.command(command(8, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 30_510);
        Check.equal("[2:0:" + Fakes.PACKAGE + ", 2:0:" + Fakes.PACKAGE + "]", platform.dispatched.toString(),
                "a session that is playing by the read is paused, whatever was asked of it before");
        // What was asked of one session says nothing of another's.
        platform.current = Fakes.snapshot(3, 0, "Song");
        refresh(bridge, sink, 31_000);
        bridge.command(command(9, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), 31_010);
        platform.dispatched.clear();
        platform.current = new Snapshot("org.example.other", 3, 0, 1f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "", "", 200000, null, "other");
        refresh(bridge, sink, 31_500);
        bridge.command(command(10, Protocol.OP_TOGGLE, 0, "org.example.other"), 31_510);
        Check.equal("[2:0:org.example.other]", platform.dispatched.toString(), "and another session's is its own");
    }

    /** A picture that cannot be read, or is not worth reading, is no picture; it is not tried again. */
    private static void artworkFailures() throws Exception {
        for (int problem = 0; problem < 5; problem++) {
            Object key = new Object();
            Fakes.Platform platform = new Fakes.Platform();
            Fakes.Sink sink = new Fakes.Sink();
            if (problem == 0) {
                platform.artworkProblem = new IllegalStateException("recycled");
            } else if (problem == 1) {
                platform.artworkProblem = new OutOfMemoryError("a huge bitmap");
            } else if (problem == 2) {
                // The platform has no picture for the key: null.
            } else if (problem == 3) {
                platform.pictures.put(key, Fakes.solid(4097, 1, 0xFF000000));
            } else {
                platform.pictures.put(key, Fakes.solid(0, 0, 0xFF000000));
            }
            Bridge bridge = bridge(platform, sink);
            platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song"), key);
            bridge.step(0);
            Check.equal(Arrays.asList(HELLO, NOW), sink.types(), "no ARTWORK for failure " + problem);
            Check.equal("0", sink.decoded(1).get("artwork"), "the NOW names none for failure " + problem);
            platform.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 2"), key);
            bridge.poke();
            bridge.step(300);
            Check.equal(1, platform.artworkLoads, "a picture that failed is not read again: failure " + problem);
        }
    }

    private static void commands() throws Exception {
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.snapshot(3, 0, "Song");
        bridge.step(0);
        sink.clear();
        long now = 10_000;
        // [op, argument, package, expected status, expected dispatch]
        Object[][] table = {
            {Protocol.OP_TOGGLE, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "2:0:" + Fakes.PACKAGE},
            {Protocol.OP_PLAY, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "1:0:" + Fakes.PACKAGE},
            {Protocol.OP_PAUSE, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "2:0:" + Fakes.PACKAGE},
            {Protocol.OP_NEXT, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "4:0:" + Fakes.PACKAGE},
            {Protocol.OP_PREVIOUS, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "5:0:" + Fakes.PACKAGE},
            {Protocol.OP_SEEK, 95_000L, Fakes.PACKAGE, Protocol.STATUS_SENT, "6:95000:" + Fakes.PACKAGE},
            {Protocol.OP_SEEK, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "6:0:" + Fakes.PACKAGE},
            {Protocol.OP_SEEK, Protocol.MAX_MS, Fakes.PACKAGE, Protocol.STATUS_SENT, "6:" + Protocol.MAX_MS + ":" + Fakes.PACKAGE},
            {Protocol.OP_SKIP_FORWARD, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "7:0:" + Fakes.PACKAGE},
            {Protocol.OP_SKIP_BACKWARD, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "8:0:" + Fakes.PACKAGE},
            {Protocol.OP_STOP, 0L, Fakes.PACKAGE, Protocol.STATUS_SENT, "9:0:" + Fakes.PACKAGE},
            {Protocol.OP_SEEK, -1L, Fakes.PACKAGE, Protocol.STATUS_FAILED, null},
            {Protocol.OP_SEEK, Protocol.MAX_MS + 1, Fakes.PACKAGE, Protocol.STATUS_FAILED, null},
            {0, 0L, Fakes.PACKAGE, Protocol.STATUS_NOT_SUPPORTED, null},
            {10, 0L, Fakes.PACKAGE, Protocol.STATUS_NOT_SUPPORTED, null},
            {200, 0L, Fakes.PACKAGE, Protocol.STATUS_NOT_SUPPORTED, null},
            {Protocol.OP_PLAY, 0L, "org.example.other", Protocol.STATUS_NO_SUCH_SESSION, null},
            {Protocol.OP_PLAY, 0L, "not a package", Protocol.STATUS_NO_SUCH_SESSION, null},
            {Protocol.OP_PLAY, 0L, "", Protocol.STATUS_NO_SUCH_SESSION, null},
        };
        long id = 100;
        for (Object[] row : table) {
            sink.clear();
            platform.dispatched.clear();
            now += 1000;
            bridge.command(command(id, (Integer) row[0], (Long) row[1], (String) row[2]), now);
            Check.equal(RESULT, sink.type(0), "a RESULT answers");
            Map<String, String> result = sink.decoded(0);
            Check.equal(String.valueOf(id), result.get("id"), "with the command's id: " + Arrays.toString(row));
            Check.equal(String.valueOf(row[3]), result.get("status"), "the status of " + Arrays.toString(row));
            Check.equal(row[4] == null ? "[]" : "[" + row[4] + "]", platform.dispatched.toString(),
                    "what reaches the session for " + Arrays.toString(row));
            id++;
        }
        // The toggle follows the state the session is in now.
        platform.current = Fakes.snapshot(2, 0, "Song");
        platform.dispatched.clear();
        now += 1000;
        refresh(bridge, sink, now);
        bridge.command(command(500, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), now);
        Check.equal("[1:0:" + Fakes.PACKAGE + "]", platform.dispatched.toString(), "a paused session is played");
        for (int state : new int[] {3, 4, 5, 6, 8, 9, 10, 11}) {
            platform.current = Fakes.snapshot(state, 0, "Song");
            platform.dispatched.clear();
            now += 1000;
            refresh(bridge, sink, now);
            bridge.command(command(501, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), now);
            Check.equal("[2:0:" + Fakes.PACKAGE + "]", platform.dispatched.toString(), "a session in state " + state + " is paused");
        }
        // The action the session does not offer: not supported, and nothing reaches it.
        long[][] offers = {
            {Protocol.OP_PLAY, 4 | 512}, {Protocol.OP_PAUSE, 2 | 512}, {Protocol.OP_NEXT, 32}, {Protocol.OP_PREVIOUS, 16},
            {Protocol.OP_SEEK, 256}, {Protocol.OP_SKIP_FORWARD, 64}, {Protocol.OP_SKIP_BACKWARD, 8}, {Protocol.OP_STOP, 1},
        };
        for (long[] offer : offers) {
            int op = (int) offer[0];
            long mask = offer[1];
            for (long actions : new long[] {0, Long.lowestOneBit(mask), mask & ~Long.lowestOneBit(mask), Fakes.ALL_ACTIONS & ~mask,
                    1L << 20, -1L}) {
                platform.current = Fakes.withActions(Fakes.snapshot(2, 0, "Song"), actions);
                platform.dispatched.clear();
                now += 1000;
                refresh(bridge, sink, now);
                bridge.command(command(600, op, 1000, Fakes.PACKAGE), now);
                boolean offered = (actions & mask) != 0;
                Check.equal(offered ? "0" : "2", sink.decoded(0).get("status"),
                        "op " + op + " with actions " + actions + (offered ? " is sent" : " is not supported"));
                Check.equal(offered ? 1 : 0, platform.dispatched.size(), "and reaches the session or not: op " + op + " " + actions);
            }
        }
        // The toggle needs the action of the op it turns into.
        platform.current = Fakes.withActions(Fakes.snapshot(3, 0, "Song"), 4);
        now += 1000;
        refresh(bridge, sink, now);
        bridge.command(command(650, Protocol.OP_TOGGLE, 0, Fakes.PACKAGE), now);
        Check.equal("2", sink.decoded(0).get("status"), "a playing session that offers only PLAY cannot be toggled");
        // The platform fails.
        platform.current = Fakes.snapshot(3, 0, "Song");
        platform.dispatchThrows = true;
        now += 1000;
        refresh(bridge, sink, now);
        bridge.command(command(700, Protocol.OP_PLAY, 0, Fakes.PACKAGE), now);
        Check.equal("3", sink.decoded(0).get("status"), "a session that fails the call is a failure");
        platform.dispatchThrows = false;
        platform.dispatchStatus = Protocol.STATUS_FAILED;
        now += 1000;
        sink.clear();
        bridge.command(command(701, Protocol.OP_PLAY, 0, Fakes.PACKAGE), now);
        Check.equal("3", sink.decoded(0).get("status"), "and a call that says failed");
        platform.dispatchStatus = 77;
        now += 1000;
        sink.clear();
        bridge.command(command(702, Protocol.OP_PLAY, 0, Fakes.PACKAGE), now);
        Check.equal("3", sink.decoded(0).get("status"), "and any status but sent");
        platform.dispatchStatus = Protocol.STATUS_SENT;
        platform.failReads = true;
        now += 1000;
        refresh(bridge, sink, now);
        bridge.command(command(703, Protocol.OP_PLAY, 0, Fakes.PACKAGE), now);
        Check.equal("3", sink.decoded(0).get("status"), "a platform that could not be read is a failure");
        platform.failReads = false;
        // No session at all.
        platform.current = null;
        now += 1000;
        refresh(bridge, sink, now);
        bridge.command(command(704, Protocol.OP_PLAY, 0, Fakes.PACKAGE), now);
        Check.equal("1", sink.decoded(0).get("status"), "no session: no such session");
        // A command makes the bridge look again at once (the state will have changed).
        platform.current = Fakes.snapshot(3, 0, "Song");
        Fakes.Platform fresh = new Fakes.Platform();
        Fakes.Sink freshSink = new Fakes.Sink();
        Bridge freshBridge = bridge(fresh, freshSink);
        fresh.current = Fakes.snapshot(3, 0, "Song");
        freshBridge.step(0);
        freshSink.clear();
        fresh.current = Fakes.snapshot(2, 0, "Song");
        freshBridge.command(command(1, Protocol.OP_PAUSE, 0, Fakes.PACKAGE), 400);
        Check.equal(Arrays.asList(RESULT), freshSink.types(), "the RESULT is written at once");
        freshBridge.step(400);
        Check.equal(Arrays.asList(RESULT, NOW), freshSink.types(), "and the new state follows");
    }

    /** At most 8 commands carried out in any second. */
    private static void commandRate() throws Exception {
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.current = Fakes.snapshot(3, 0, "Song");
        bridge.step(0);
        sink.clear();
        int sent = 0;
        for (int i = 0; i < 20; i++) {
            bridge.command(command(i, Protocol.OP_NEXT, 0, Fakes.PACKAGE), 5000 + i * 10);
        }
        for (int i = 0; i < 20; i++) {
            if (sink.decoded(i).get("status").equals("0")) {
                sent++;
            } else {
                Check.equal("3", sink.decoded(i).get("status"), "the rest fail");
            }
        }
        Check.equal(8, sent, "eight in the first second");
        Check.equal(8, platform.dispatched.size(), "and no more reached the session");
        sink.clear();
        bridge.command(command(100, Protocol.OP_NEXT, 0, Fakes.PACKAGE), 5999);
        Check.equal("3", sink.decoded(0).get("status"), "a second after the first is not yet a second after the eighth");
        sink.clear();
        bridge.command(command(101, Protocol.OP_NEXT, 0, Fakes.PACKAGE), 6000);
        Check.equal("0", sink.decoded(0).get("status"), "the window moves on: one place is free a second after the first");
        sink.clear();
        bridge.command(command(102, Protocol.OP_NEXT, 0, Fakes.PACKAGE), 6000);
        Check.equal("3", sink.decoded(0).get("status"), "and only one");
        // A flood of commands never reads the platform: the reads are the bridge's own, at most one in 250 ms.
        platform.reads = 0;
        for (int i = 0; i < 100; i++) {
            bridge.command(command(i, 200, 0, Fakes.PACKAGE), 20_000);
        }
        for (int i = 0; i < 100; i++) {
            bridge.command(command(i, Protocol.OP_PLAY, 0, Fakes.PACKAGE), 30_000);
        }
        Check.equal(0, platform.reads, "a flood of commands reads the platform not at all");
    }

    // Every limit holds at the operation it limits, by the clock at that operation: a read, a conversion or a call
    // that takes time does not let the next frame or call come early.

    /** A first read of 180 ms, then every read at once: the NOW goes out at 180, and the next one 250 ms later. */
    private static void nowTimesAtTheSink() throws Exception {
        Fakes.Clock clock = new Fakes.Clock();
        Fakes.Platform platform = new Fakes.Platform();
        platform.clock = clock;
        platform.readCosts.add(180L);
        Fakes.Sink sink = new Fakes.Sink();
        sink.clock = clock;
        Bridge bridge = new Bridge(platform, sink, 1, clock);
        platform.current = Fakes.snapshot(2, 0, "T0");
        bridge.step(clock.now);
        for (long t = 0; t <= 3000; t += 10) {
            clock.reach(t);
            if (t % 50 == 0) {
                platform.current = Fakes.snapshot(2, 0, "T" + t);
                bridge.poke();
            }
            bridge.step(clock.now);
        }
        java.util.List<Long> nows = new java.util.ArrayList<>();
        for (int i = 0; i < sink.frames.size(); i++) {
            if (sink.type(i) == NOW) {
                nows.add(sink.times.get(i));
            }
        }
        Check.isTrue(nows.size() >= 10, "a NOW about four times a second: " + nows);
        Check.equal(180L, nows.get(0), "the first NOW goes out when the read is over");
        for (int i = 1; i < nows.size(); i++) {
            Check.isTrue(nows.get(i) - nows.get(i - 1) >= 250, "two NOW are 250 ms apart at the sink: " + nows);
        }
    }

    /** The same for the pictures: a second apart, and 4 MiB in a minute, at the sink, with a slow first read. */
    private static void pictureTimesAtTheSink() throws Exception {
        Fakes.Clock pictureClock = new Fakes.Clock();
        Fakes.Platform pictures = new Fakes.Platform();
        pictures.clock = pictureClock;
        pictures.readCosts.add(180L);
        Object[] keys = new Object[6];
        for (int i = 0; i < keys.length; i++) {
            keys[i] = new Object();
            pictures.pictures.put(keys[i], Fakes.solid(512, 512, 0xFF000000 | (i + 1) * 0x0F0F0F));
        }
        Fakes.Sink pictureSink = new Fakes.Sink();
        pictureSink.clock = pictureClock;
        Bridge pictureBridge = new Bridge(pictures, pictureSink, 1, pictureClock);
        pictures.current = Fakes.withKey(Fakes.snapshot(3, 0, "Song 0"), keys[0]);
        pictureBridge.step(0);
        for (long t = 10; t <= 130_000; t += 10) {
            pictureClock.reach(t);
            if (t % 1000 == 0) {
                pictures.current = Fakes.withKey(Fakes.snapshot(3, t, "Song " + t), keys[(int) ((t / 1000) % keys.length)]);
                pictureBridge.poke();
            }
            pictureBridge.step(pictureClock.now);
        }
        java.util.List<Long> artworkTimes = new java.util.ArrayList<>();
        for (int i = 0; i < pictureSink.frames.size(); i++) {
            if (pictureSink.type(i) == ARTWORK) {
                artworkTimes.add(pictureSink.times.get(i));
            }
        }
        Check.isTrue(artworkTimes.size() >= 6, "pictures went out all the same: " + artworkTimes);
        Check.equal(180L, artworkTimes.get(0), "the first picture goes out when the read is over");
        for (int i = 0; i < artworkTimes.size(); i++) {
            long inWindow = 0;
            for (int j = 0; j <= i; j++) {
                if (artworkTimes.get(j) > artworkTimes.get(i) - 60_000) {
                    inWindow += Protocol.MAX_ARTWORK_PAYLOAD;
                }
                if (j > 0 && j <= i) {
                    Check.isTrue(artworkTimes.get(j) - artworkTimes.get(j - 1) >= 1000,
                            "a picture at most once a second at the sink: " + artworkTimes);
                }
            }
            Check.isTrue(inWindow <= Protocol.ARTWORK_BYTES_PER_MINUTE,
                    "at most 4 MiB of pictures in 60 s at the sink, at " + artworkTimes.get(i) + ": " + artworkTimes);
        }

    }

    /** Nine commands in a second: the first is slow to be carried out, the rest follow it at once. */
    private static void dispatchTimesAtTheSession() throws Exception {
        Fakes.Clock commandClock = new Fakes.Clock();
        Fakes.Platform sessions = new Fakes.Platform();
        sessions.clock = commandClock;
        Fakes.Sink commandSink = new Fakes.Sink();
        Bridge commandBridge = new Bridge(sessions, commandSink, 1, commandClock);
        sessions.current = Fakes.snapshot(3, 0, "Song");
        commandBridge.step(0);
        sessions.readCosts.add(1000L);
        commandBridge.command(command(1, Protocol.OP_NEXT, 0, Fakes.PACKAGE), 0);
        commandClock.reach(1000);
        for (int i = 2; i <= 8; i++) {
            commandBridge.command(command(i, Protocol.OP_NEXT, 0, Fakes.PACKAGE), 1000);
        }
        commandClock.reach(1001);
        commandBridge.command(command(9, Protocol.OP_NEXT, 0, Fakes.PACKAGE), 1001);
        for (int i = 0; i < sessions.dispatchTimes.size(); i++) {
            int inSecond = 0;
            for (int j = 0; j <= i; j++) {
                if (sessions.dispatchTimes.get(j) > sessions.dispatchTimes.get(i) - 1000) {
                    inSecond++;
                }
            }
            Check.isTrue(inSecond <= Protocol.COMMANDS_PER_SECOND,
                    "at most 8 calls to a session in a second: " + sessions.dispatchTimes);
        }
    }

    /** The position of a NOW is where the playback is when the frame is written, whatever was done between the read and the write. */
    private static void positionAtThePublication() throws Exception {
        Fakes.Clock clock = new Fakes.Clock();
        Fakes.Platform platform = new Fakes.Platform();
        platform.clock = clock;
        platform.artworkCost = 700;
        Object key = new Object();
        platform.pictures.put(key, Fakes.solid(8, 8, 0xFF336699));
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = new Bridge(platform, sink, 1, clock);
        platform.current = Fakes.withKey(Fakes.snapshot(3, 10_000, "Song"), key);
        bridge.step(0);
        Check.equal(Arrays.asList(HELLO, ARTWORK, NOW), sink.types(), "the picture and the NOW");
        Check.equal("10700", sink.decoded(2).get("position"), "the position is the one at the write: 700 ms after the read");
        // A paused session, and one that does not say, are not moved.
        Fakes.Platform paused = new Fakes.Platform();
        paused.clock = clock;
        paused.artworkCost = 700;
        paused.pictures.put(key, Fakes.solid(8, 8, 0xFF336699));
        Fakes.Sink pausedSink = new Fakes.Sink();
        Bridge pausedBridge = new Bridge(paused, pausedSink, 1, clock);
        paused.current = Fakes.withKey(Fakes.snapshot(2, 10_000, "Song"), key);
        pausedBridge.step(clock.now);
        Check.equal("10000", pausedSink.decoded(2).get("position"), "a paused session does not move on");
        Object another = new Object();
        paused.pictures.put(another, Fakes.solid(8, 8, 0xFF993366));
        paused.current = Fakes.withKey(Fakes.snapshot(3, -1, "Song"), another);
        pausedBridge.poke();
        clock.reach(clock.now + 2000);
        pausedBridge.step(clock.now);
        Check.equal("-1", pausedSink.decoded(pausedSink.frames.size() - 1).get("position"), "an unknown position stays unknown");
    }

    /**
     * The platform samples a session's position somewhere in its read, and the tool counts from the time before the read
     * began: a read that takes 400 ms carries the position forward by what it took, and does not lose it.
     */
    private static void positionAnchorBeforeTheRead() throws Exception {
        Fakes.Clock clock = new Fakes.Clock();
        Fakes.Platform platform = new Fakes.Platform();
        platform.clock = clock;
        platform.readCosts.add(400L);
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = new Bridge(platform, sink, 1, clock);
        // The platform sampled the position as the read began (the fake gives the session as it was then).
        platform.current = Fakes.snapshot(3, 10_000, "Song");
        bridge.step(0);
        Check.equal(Arrays.asList(HELLO, NOW), sink.types(), "HELLO and the NOW");
        Check.equal("10400", sink.decoded(1).get("position"), "the position counts from before the read, which took 400 ms");
    }

    /** The position that a NOW promised does not run past the end of the track: held at its end, the next callback 2500 ms later is no seek. */
    private static void positionAtTheEnd() throws Exception {
        Fakes.Platform ending = new Fakes.Platform();
        Fakes.Sink endingSink = new Fakes.Sink();
        Bridge endingBridge = bridge(ending, endingSink);
        ending.current = new Snapshot(Fakes.PACKAGE, 3, 10_000, 1f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "Artist", "Album",
                10_000, null, "h");
        endingBridge.step(0);
        endingSink.clear();
        endingBridge.poke();
        endingBridge.step(2500);
        Check.equal(0, endingSink.frames.size(), "a position held at the end of the track is where the NOW said it would be");
        ending.current = new Snapshot(Fakes.PACKAGE, 3, 1000, 1f, Fakes.ALL_ACTIONS, 1, 2, 1, "Song", "Artist", "Album",
                10_000, null, "h");
        endingBridge.poke();
        endingBridge.step(5000);
        Check.equal(1, endingSink.frames.size(), "and one that went back to the start is a seek");
    }

    /** A platform that fails is retried, and the tool ends only when it keeps failing. */
    private static void failures() throws Exception {
        Fakes.Platform platform = new Fakes.Platform();
        Fakes.Sink sink = new Fakes.Sink();
        Bridge bridge = bridge(platform, sink);
        platform.failReads = true;
        long wake = bridge.step(0);
        Check.equal(1000L, wake, "a failed read is tried again in a second");
        Check.equal(Arrays.asList(HELLO), sink.types(), "and writes only HELLO");
        platform.current = Fakes.snapshot(3, 0, "Song");
        platform.failReads = false;
        bridge.step(1000);
        Check.equal(Arrays.asList(HELLO, NOW), sink.types(), "the retry succeeds");
        Fakes.Platform dead = new Fakes.Platform();
        dead.failReads = true;
        Bridge deadBridge = bridge(dead, new Fakes.Sink());
        long at = 0;
        boolean fatal = false;
        for (int i = 0; i < Bridge.MAX_READ_FAILURES + 2 && !fatal; i++) {
            try {
                at = deadBridge.step(at);
            } catch (Bridge.FatalException problem) {
                fatal = true;
            }
        }
        Check.isTrue(fatal, "a platform that keeps failing ends the tool");
        Check.equal(Bridge.MAX_READ_FAILURES, dead.reads, "after exactly that many reads");
        // A success in between resets the count.
        Fakes.Platform flaky = new Fakes.Platform();
        Bridge flakyBridge = bridge(flaky, new Fakes.Sink());
        flaky.current = Fakes.snapshot(3, 0, "Song");
        long t = 0;
        for (int round = 0; round < 10; round++) {
            flaky.failReads = true;
            for (int i = 0; i < Bridge.MAX_READ_FAILURES - 1; i++) {
                flakyBridge.poke();
                t += 1000;
                flakyBridge.step(t);
            }
            flaky.failReads = false;
            flakyBridge.poke();
            t += 1000;
            flakyBridge.step(t);
        }
        // A broken output ends the tool at once.
        Fakes.Sink broken = new Fakes.Sink();
        broken.fail = true;
        Check.throwsA(IOException.class, () -> bridge(new Fakes.Platform(), broken).step(0), "a write that fails is the caller's");
    }
}
