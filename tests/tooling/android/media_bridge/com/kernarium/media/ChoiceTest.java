// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.util.ArrayList;
import java.util.List;

/** Which session the host is told about, and what a Snapshot does to what the platform gives it. */
public final class ChoiceTest {
    private ChoiceTest() {}

    private static SessionChoice.Candidate candidate(String name, boolean key, boolean playing, long changed) {
        return new SessionChoice.Candidate(name, name, key, playing, changed);
    }

    public static void main(String[] args) {
        List<SessionChoice.Candidate> none = new ArrayList<>();
        Check.equal(null, SessionChoice.choose(none), "no session, no choice");

        SessionChoice.Candidate key = candidate("a.key", true, false, 5);
        SessionChoice.Candidate playing = candidate("b.playing", false, true, 9);
        SessionChoice.Candidate older = candidate("c.older", false, true, 3);
        SessionChoice.Candidate idle = candidate("d.idle", false, false, 99);
        List<SessionChoice.Candidate> all = new ArrayList<>(List.of(idle, older, playing, key));
        Check.equal(key, SessionChoice.choose(all), "the media key session wins even when it does not play");
        all.remove(key);
        Check.equal(playing, SessionChoice.choose(all), "else the playing session that changed last");
        all.remove(playing);
        Check.equal(older, SessionChoice.choose(all), "else the only one that plays");
        all.remove(older);
        Check.equal(null, SessionChoice.choose(all), "a session that is neither key nor playing is not told");
        Check.equal("f.key", SessionChoice.choose(List.of(candidate("e.key", true, true, 1), candidate("f.key", true, true, 2),
                candidate("g.p", false, true, 50))).packageName, "two flagged key sessions: the one that changed last");
        Check.equal(null, SessionChoice.choose(List.of(candidate("not a package", true, true, 1), candidate("1bad", false, true, 2))),
                "a session whose package is no package name is never chosen");

        // Two changes at one time: the one that the tool was told of later, and where neither was, the one listed first.
        Check.equal("h.second", SessionChoice.choose(List.of(
                new SessionChoice.Candidate("h.first", "h.first", false, true, 7, 1),
                new SessionChoice.Candidate("h.second", "h.second", false, true, 7, 2))).packageName,
                "at one time, the change that was told of later is the later");
        Check.equal("i.first", SessionChoice.choose(List.of(
                new SessionChoice.Candidate("i.first", "i.first", false, true, 7, 0),
                new SessionChoice.Candidate("i.second", "i.second", false, true, 7, 0))).packageName,
                "and with neither told of, the one listed first");
        Check.equal("j.old", SessionChoice.choose(List.of(
                new SessionChoice.Candidate("j.old", "j.old", false, true, 8, 0),
                new SessionChoice.Candidate("j.new", "j.new", false, true, 7, 99))).packageName,
                "the time decides before the order");

        // A Snapshot is bounded whatever the platform says.
        Snapshot s = new Snapshot("org.example.a", 99, Long.MAX_VALUE, Float.NaN, -1L, -5, 70000, 7, "t", null, null, 0, null, null);
        Check.equal(0, s.state, "a state outside 0 to 11 is 0");
        Check.equal(1_000_000_000_000L, s.positionMs, "a huge position is 10^12 ms");
        Check.equal(0f, s.speed, "NaN speed is 0");
        Check.equal(0, s.usage, "a negative usage is 0");
        Check.equal(0, s.contentType, "a content type above u16 is 0");
        Check.equal(0, s.playbackType, "an unknown playback type is 0");
        Check.equal(-1L, s.durationMs, "a duration of 0 is unknown");
        Check.equal(0, s.artist.length, "a missing text is empty");
        StringBuilder long5000 = new StringBuilder();
        for (int i = 0; i < 5000; i++) {
            long5000.append('a');
        }
        Snapshot longText = new Snapshot("org.example.a", 3, 0, 1f, 0, 0, 0, 1, long5000, long5000, long5000, 5, null, null);
        Check.equal(1024, longText.title.length, "a title is cut at 1024 bytes");
        Check.equal(1024, longText.artist.length, "an artist is cut at 1024 bytes");
        Check.equal(1024, longText.album.length, "an album is cut at 1024 bytes");
        Check.equal(-1L, new Snapshot("org.example.a", 3, -7, 1f, 0, 0, 0, 1, "", "", "", 5, null, null).positionMs, "a negative position is unknown");
        Check.equal(16f, new Snapshot("org.example.a", 3, 0, 1e9f, 0, 0, 0, 1, "", "", "", 5, null, null).speed, "a huge speed is the largest");
        Check.equal(-16f, new Snapshot("org.example.a", 3, 0, Float.NEGATIVE_INFINITY, 0, 0, 0, 1, "", "", "", 5, null, null).speed,
                "an infinite speed is the largest");
        Check.equal(1_000_000_000_000L, new Snapshot("org.example.a", 3, 0, 1f, 0, 0, 0, 1, "", "", "", Long.MAX_VALUE, null, null).durationMs,
                "a huge duration is 10^12 ms");
        Check.throwsA(IllegalArgumentException.class, () -> new Snapshot("not a package", 3, 0, 1f, 0, 0, 0, 1, "", "", "", 5, null, null),
                "a snapshot of no package");
        for (int state = 0; state <= 11; state++) {
            boolean playingSet = state == 3 || state == 4 || state == 5 || state == 6 || state == 8 || state >= 9;
            Check.equal(playingSet, Snapshot.isPlayingState(state), "state " + state + " plays or not as the host's set says");
        }
        Check.pass("ChoiceTest");
    }
}
