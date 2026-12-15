#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The GNSS listener runner without a guest.

run_android_gnss_listener.py boots a release with the test launcher whose ``interrupted:`` source takes an approximate
position back in the second buffer of one epoch, reads what the platform's listeners were given through the location
probe, and judges the row. This test runs everything of it that does not need the guest: the source's record parsed from
the lines the launcher writes (the same literals the source's unit test asserts), the judgement of that record on
records it must accept and on records that differ one way at a time (a cut that did not land is never a pass: earlier
sessions that cut, a cut outside the probe's window, a log that hides the last session, a result of an earlier run, a
stall that merges two epoch timers), the judgement of the probe's result (the leak of an image without the fix, a
listener given nothing after the cut), the whole run against a scripted guest, and the names the runner shares with the
probe application and the source.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import importlib.util
import io
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

TESTS = Path(__file__).resolve().parents[2]
REPOSITORY = TESTS.parent
INTEGRATION = TESTS / "integration/android"
SCRIPT = INTEGRATION / "run_android_gnss_listener.py"
SPEC = importlib.util.spec_from_file_location("run_android_gnss_listener", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)

PROBE = INTEGRATION / "location"
ACTIVITY = PROBE / "app/src/org/example/andarium/locationprobe/LocationActivity.java"
MANIFEST = PROBE / "app/AndroidManifest.xml"
SOURCE = REPOSITORY / "darwin/device/gnss/test_source.cpp"

ON_MS = 1_794_318_330_000
SECONDS = 14
#: A probe that listens SECONDS from its last begin: the receiver powers on a moment after the begin (0 to 1 s in the
#: controls) and off as the probe writes its result, which the runner reads a poll later.
SESSION_MS = 14_200
BEGIN_BEFORE_ON_MS = 300
READ_AFTER_OFF_MS = 300
CUT_WINDOW = (ON_MS - BEGIN_BEFORE_ON_MS, ON_MS + SESSION_MS + READ_AFTER_OFF_MS)


def lines_for(
    groups: list[str],
    on_ms: int = ON_MS,
    off_ms: int | None = None,
    power_off: bool = True,
    starts: dict[int, int] | None = None,
    offsets: dict[tuple[int, int], int] | None = None,
) -> list[str]:
    """The record the launcher writes for a session whose epochs answered as `groups` say: one string of f (fix) and w
    (withdrawn) per group. A group begins 1000 ms (+5 ms) after the one before, as the epoch timer makes it, and its
    queries follow each other a millisecond apart; `starts` (group -> ms after the power-on) and `offsets` ((group,
    index) -> ms after the group's start) move them."""
    starts = starts or {}
    offsets = offsets or {}
    lines = [f"GNSS test source: power on at {on_ms} ms"]
    number = 0
    previous = None
    for group, answers in enumerate(groups):
        start = starts.get(group, 0 if group == 0 else 1000 * group + 5)
        for index, answer in enumerate(answers):
            at = on_ms + start + offsets.get((group, index), index)
            gap = -1 if previous is None else at - previous
            lines.append(
                f"GNSS test source: query {number} group {group} index {index} at {at} ms gap {gap} ms: "
                + ("withdrawn" if answer == "w" else "fix")
            )
            number += 1
            previous = at
    if power_off:
        lines.append(
            f"GNSS test source: power off at {on_ms + SESSION_MS if off_ms is None else off_ms} ms"
        )
    return lines


#: What the real device does (tests/unit/gnss/gnss_interrupted_epoch_tests.cpp): the first epoch's queries are three or
#: four, every other epoch is a make and two buffers, and the cut epoch is those three with the second buffer withdrawn,
#: the new epoch made and the guest's next buffer. A probe listening for SECONDS covers fourteen epochs.
GOOD = ["ffff"] + ["fff"] * 3 + ["ffwff"] + ["fff"] * 9


def sessions_of(*texts: list[str]) -> list:
    return runner.parse_record("\n".join(line for text in texts for line in text))


def cut_group_of(groups: list[str]) -> int:
    """The group the record cuts, or the default for a record that has no cut."""
    return next(
        (number for number, answers in enumerate(groups) if "w" in answers),
        runner.DEFAULT_CUT_GROUP,
    )


def evidence_of(
    groups: list[str],
    window: tuple[int, int] = CUT_WINDOW,
    group: int | None = None,
    seconds: int = SECONDS,
    **record,
):
    return runner.cut_evidence(
        sessions_of(lines_for(groups, **record)),
        window,
        cut_group_of(groups) if group is None else group,
        seconds,
    )


GOOD_RESULT = {
    "expect": "approximate",
    "run_id": "gnss",
    "passed": True,
    "fixes": 12,
    "nmea_sentences": 72,
    "nmea_altitude": False,
    "nmea_speed": False,
    "gga_qualities": ["6"],
    "min_accuracy": 5000.0,
    "nmea_sample": ["$GPGGA,...,6,..."],
}
#: An image whose policy hands an epoch with no fix to a listener as written: the cut epoch's GGA and RMC reach it.
LEAK_RESULT = {
    **GOOD_RESULT,
    "passed": False,
    "nmea_altitude": True,
    "nmea_speed": True,
    "nmea_sentences": 77,
}


class RecordTests(unittest.TestCase):
    def test_the_lines_the_source_writes_parse(self) -> None:
        # The literals of tests/unit/gnss/test_source_tests.cpp, line for line.
        text = "\n".join(
            [
                "GNSS test source: power on at 1794318330000 ms",
                "GNSS test source: query 0 group 0 index 0 at 1794318331000 ms gap -1 ms: fix",
                "GNSS test source: query 7 group 2 index 1 at 1794318331000 ms gap 4 ms: fix",
                "GNSS test source: query 9 group 4 index 2 at 1794318335006 ms gap 3 ms: withdrawn",
                "GNSS test source: power off at 1794318340000 ms",
            ]
        )
        sessions = runner.parse_record(text)
        self.assertEqual(len(sessions), 1)
        self.assertEqual(sessions[0].on_ms, 1794318330000)
        self.assertEqual(sessions[0].off_ms, 1794318340000)
        self.assertEqual(
            [(q.number, q.group, q.index, q.gap_ms, q.withdrawn) for q in sessions[0].queries],
            [(0, 0, 0, -1, False), (7, 2, 1, 4, False), (9, 4, 2, 3, True)],
        )

    def test_the_source_writes_the_lines_the_runner_reads(self) -> None:
        text = SOURCE.read_text()
        for fragment in (
            '"GNSS test source: query "',
            '" group "',
            '" index "',
            '" ms gap "',
            '" ms: "',
            '"withdrawn"',
            '"fix"',
            '"GNSS test source: power "',
            '" at "',
            '"interrupted:"',
        ):
            self.assertIn(fragment, text)

    def test_other_lines_are_not_read(self) -> None:
        text = "\n".join(
            [
                "GNSS test source: query 3 group 1 index 0 at 5 ms gap 1000 ms: fix",  # before any power-on
                "[    1.234567] some kernel line",
                "GNSS test source: power on at 100 ms",
                "uml: launcher noise",
                "GNSS test source: query 0 group 0 index 0 at 200 ms gap -1 ms: fix",
                "GNSS test source: power off at 300 ms",
                "GNSS test source: query 1 group 0 index 1 at 301 ms gap 1 ms: fix",  # after the power-off
                "GNSS test source: power on at 400 ms",
                "  GNSS test source: query 0 group 0 index 0 at 500 ms gap -1 ms: withdrawn  ",
            ]
        )
        sessions = runner.parse_record(text)
        self.assertEqual([len(session.queries) for session in sessions], [1, 1])
        self.assertTrue(sessions[1].queries[0].withdrawn)
        self.assertIsNone(sessions[1].off_ms)


class CutEvidenceTests(unittest.TestCase):
    def reject(
        self,
        groups: list[str],
        message: str,
        window: tuple[int, int] = CUT_WINDOW,
        group: int | None = None,
        seconds: int = SECONDS,
        **record,
    ) -> None:
        with self.assertRaises(runner.NoCut) as caught:
            evidence_of(groups, window, group, seconds, **record)
        self.assertIn(message, str(caught.exception))

    def test_the_cut_the_device_makes_is_accepted(self) -> None:
        evidence = evidence_of(GOOD)
        self.assertEqual(
            (
                evidence.withdrawn.group,
                evidence.withdrawn.index,
                evidence.before,
                evidence.cut_queries,
                evidence.after,
            ),
            (4, 2, 3, 5, 3),
        )
        self.assertIn("withdraw the fix at query 15", evidence.describe())

    def test_the_first_epoch_may_hold_three_or_four_queries(self) -> None:
        self.assertEqual(evidence_of(["fff"] + GOOD[1:]).withdrawn.group, 4)
        self.assertEqual(evidence_of(["ffff"] + GOOD[1:]).withdrawn.group, 4)
        self.reject(["ff"] + GOOD[1:], "the first group holds 2 queries")
        self.reject(["fffff"] + GOOD[1:], "the first group holds 5 queries")

    def test_no_withdrawn_query_is_no_cut(self) -> None:
        self.reject(["fff"] * 14, "no withdrawn query in the receiver's last power session")
        with self.assertRaises(runner.NoCut):
            runner.cut_evidence([], CUT_WINDOW, 4, SECONDS)

    def test_a_session_outside_the_probes_window_is_no_cut(self) -> None:
        self.reject(GOOD, "not powered on in the probe's window", (ON_MS + 60_000, ON_MS + 70_000))
        self.reject(GOOD, "not powered on in the probe's window", (ON_MS - 60_000, ON_MS - 1))

    def test_a_cut_in_another_group_than_the_source_was_given_is_no_cut(self) -> None:
        self.reject(GOOD, "not the group 3 the source was given", group=3)
        self.assertEqual(evidence_of(GOOD, group=4).withdrawn.group, 4)

    def test_a_cut_that_is_not_the_second_buffer_is_no_cut(self) -> None:
        self.reject(["fff", "fff", "fff", "fff", "fwfff"] + ["fff"] * 9, "not the third")
        self.reject(["fff", "fff", "fff", "fff", "fffwff"] + ["fff"] * 9, "not the third")

    def test_a_cut_group_of_another_shape_is_no_cut(self) -> None:
        for answers in ("ffwfff", "ffw", "ffwf", "ffwffff"):
            self.reject(["fff"] * 4 + [answers] + ["fff"] * 9, "the cut group answered")

    def test_an_epoch_split_or_grown_before_the_cut_is_no_cut(self) -> None:
        # A stall between two buffers makes two groups of one epoch; a wake adds a query.
        self.reject(
            ["fff", "fff", "ff", "f", "fff", "ffwff"] + ["fff"] * 8,
            "before the cut holds 2 queries",
            starts={g: 1000 * g + 5 for g in range(1, 14)},
        )
        self.reject(
            ["fff", "fff", "ffff", "fff", "ffwff"] + ["fff"] * 9, "before the cut holds 4 queries"
        )

    def test_a_cut_in_the_first_epochs_is_no_cut(self) -> None:
        self.reject(["ffwff"] + ["fff"] * 13, "the cut is in group 0", group=0)
        self.reject(["fff", "ffwff"] + ["fff"] * 12, "the cut is in group 1", group=1)

    def test_no_complete_epoch_after_the_cut_is_no_cut(self) -> None:
        self.reject(["fff"] * 4 + ["ffwff"], "the group after the cut holds 0 queries")
        self.reject(["fff"] * 4 + ["ffwff", "ff"], "the group after the cut holds 2 queries")

    def test_two_withdrawals_in_a_session_are_no_cut(self) -> None:
        self.reject(["fff"] * 4 + ["ffwff", "ffw"] + ["fff"] * 8, "withdrew the position 2 times")

    def test_a_record_the_source_did_not_write_is_no_cut(self) -> None:
        lines = lines_for(GOOD)
        # A jump in the numbering.
        broken = [line.replace("query 5 ", "query 6 ") for line in lines]
        with self.assertRaises(runner.NoCut):
            runner.cut_evidence(runner.parse_record("\n".join(broken)), CUT_WINDOW, 4, SECONDS)
        # A gap of a whole epoch within a group.
        broken = [
            re.sub(r"(group 2 index 1 at \d+ ms gap )1( ms)", r"\g<1>900\2", line) for line in lines
        ]
        with self.assertRaises(runner.NoCut):
            runner.cut_evidence(runner.parse_record("\n".join(broken)), CUT_WINDOW, 4, SECONDS)

    def test_a_session_that_has_not_ended_is_no_cut(self) -> None:
        sessions = runner.parse_record("\n".join(lines_for(GOOD, power_off=False)))
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(sessions, CUT_WINDOW, 4, SECONDS)
        self.assertIn("had not ended", str(caught.exception))

    # ---- M1: the probe forgets what it saw at each restart.

    def test_an_earlier_session_that_cut_is_no_cut(self) -> None:
        # What the first guest run showed: the probe's activity began three times, and each begin ended the receiver's
        # session and started another. The first had its cut, and a leak in it would have been wiped at the restart.
        window = (ON_MS - 12_000, CUT_WINDOW[1])
        first = lines_for(
            ["ffff", "fff", "fff", "fff", "ffwff", "fff", "fff"], ON_MS - 11_000, ON_MS - 3_100
        )
        second = lines_for(["ffff"], ON_MS - 2_500, ON_MS - 1_700)
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(sessions_of(first, second, lines_for(GOOD)), window, 4, SECONDS)
        self.assertIn(
            "withdrew the position before the probe's last listeners", str(caught.exception)
        )

    def test_an_earlier_session_that_did_not_cut_is_tolerated(self) -> None:
        window = (ON_MS - 5_000, CUT_WINDOW[1])
        first = lines_for(["ffff"], ON_MS - 4_000, ON_MS - 3_100)
        second = lines_for(["ffff", "fff"], ON_MS - 2_500, ON_MS - 600)
        evidence = runner.cut_evidence(
            sessions_of(first, second, lines_for(GOOD)), window, 4, SECONDS
        )
        self.assertEqual((evidence.withdrawn.group, evidence.earlier), (4, 2))
        self.assertIn("2 earlier ones", evidence.describe())

    def test_a_session_open_when_the_probe_started_that_cut_is_no_cut(self) -> None:
        # Begun before the probe's launch and still open after it: the probe's first listeners may have heard it.
        before = lines_for(
            ["ffff", "fff", "fff", "fff", "ffwff", "fff"],
            CUT_WINDOW[0] - 3_000,
            CUT_WINDOW[0] + 3_000,
        )
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(
                sessions_of(before, lines_for(GOOD, ON_MS + 3_500, ON_MS + 3_500 + SESSION_MS)),
                (CUT_WINDOW[0], CUT_WINDOW[1] + 3_500),
                4,
                SECONDS,
            )
        self.assertIn(
            "withdrew the position before the probe's last listeners", str(caught.exception)
        )

    # ---- M2: the review's four vacuous passes, and the bounds that stop them.

    def test_a_cut_after_the_probes_window_closed_is_no_cut(self) -> None:
        # Session 1 is the probe's: no cut, a clean result at 14.5 s read at 15 s. Session 2 powers on before the read,
        # cuts 3.8 s after it and ends within the wait for the close.
        window = (ON_MS, ON_MS + 15_000)
        first = lines_for(["fff"] * 14, ON_MS + 500, ON_MS + 14_600)
        second = lines_for(
            ["fff", "fff", "fff", "fff", "ffwff", "fff"], ON_MS + 14_800, ON_MS + 20_800
        )
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(sessions_of(first, second), window, 4, SECONDS)
        self.assertIn("not about the probe's 14 s", str(caught.exception))
        # The same with a session as long as the probe listens: it is the session's end that is far from the window's.
        second = lines_for(GOOD, ON_MS + 14_800, ON_MS + 28_800)
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(sessions_of(first, second), window, 4, SECONDS)
        self.assertIn("ended +13800 ms from the end of the probe's window", str(caught.exception))

    def test_a_result_read_before_the_session_it_is_said_to_be_of_is_no_cut(self) -> None:
        # A result an earlier run left, read at once (the constant run id matched it); the session that opened a moment
        # before that read is a later one's, with its cut long after.
        window = (ON_MS, ON_MS + 1_050)
        record = lines_for(["fff"] * 4 + ["ffwff"] + ["fff"] * 9, ON_MS + 1_020, ON_MS + 15_200)
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(sessions_of(record), window, 4, SECONDS)
        self.assertIn("ended +14150 ms from the end of the probe's window", str(caught.exception))

    def test_a_log_that_hides_the_last_session_is_no_cut(self) -> None:
        # Session 2 is the probe's (7.5 s to 22 s); the log ends after session 1's power-off.
        window = (ON_MS, ON_MS + 22_500)
        first = lines_for(["fff", "fff", "fff", "fff", "ffwff", "fff"], ON_MS + 500, ON_MS + 7_500)
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(sessions_of(first), window, 4, SECONDS)
        self.assertIn("not about the probe's 14 s", str(caught.exception))

    def test_a_session_that_began_after_the_judged_one_is_no_cut(self) -> None:
        # The log's last session began after the window closed (the probe's read), so what the window's last session
        # was is not what the probe heard last.
        first = lines_for(GOOD)
        second = lines_for(["fff"], ON_MS + SESSION_MS + 500, ON_MS + SESSION_MS + 800)
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(sessions_of(first, second), CUT_WINDOW, 4, SECONDS)
        self.assertIn("began after the one the probe's result is of", str(caught.exception))

    def test_a_session_that_began_before_the_probe_with_cut_group_two_is_no_cut(self) -> None:
        # Another client opens the receiver at 0.1 s, its cut lands at 2.1 s, the probe begins then and listens for 14 s:
        # the session lasts 16 s, which the old slack (2 s) accepted and the cut was before the begin.
        window = (ON_MS, ON_MS + 16_500)
        record = lines_for(["fff", "fff", "ffwff"] + ["fff"] * 13, ON_MS + 100, ON_MS + 16_100)
        with self.assertRaises(runner.NoCut) as caught:
            runner.cut_evidence(sessions_of(record), window, 2, SECONDS)
        self.assertIn("not about the probe's 14 s", str(caught.exception))

    def test_a_cut_before_the_probes_last_begin_is_no_cut(self) -> None:
        # A session at the top of the slack began 1.4 s before the probe's begin at the latest; a cut at group 4 is
        # still after the begin, and a cut at group 2 (2.0 s) is not by the margin.
        off = ON_MS + 15_400
        window = (CUT_WINDOW[0], off + READ_AFTER_OFF_MS)
        self.assertEqual(evidence_of(GOOD, window, off_ms=off).withdrawn.group, 4)
        self.reject(
            ["ffff", "fff", "ffwff"] + ["fff"] * 11,
            "after the probe's last begin",
            window,
            off_ms=off,
        )

    def test_the_session_must_last_about_as_long_as_the_probe_listens(self) -> None:
        for off in (ON_MS + 16_200, ON_MS + 11_000):
            self.reject(
                GOOD,
                "not about the probe's 14 s",
                (CUT_WINDOW[0], off + READ_AFTER_OFF_MS),
                off_ms=off,
            )
        # The slack and the lag are inside.
        for off, groups in ((ON_MS + 15_400, GOOD), (ON_MS + 11_800, GOOD[:12])):
            window = (CUT_WINDOW[0], off + READ_AFTER_OFF_MS)
            self.assertEqual(evidence_of(groups, window, off_ms=off).withdrawn.group, 4)

    def test_the_session_must_end_near_the_end_of_the_window(self) -> None:
        self.reject(GOOD, "ended -6000 ms", (CUT_WINDOW[0], ON_MS + SESSION_MS + 6_000))
        self.reject(GOOD, "ended +2500 ms", (CUT_WINDOW[0], ON_MS + SESSION_MS - 2_500))
        self.assertEqual(
            evidence_of(GOOD, (CUT_WINDOW[0], ON_MS + SESSION_MS + 4_900)).withdrawn.group, 4
        )
        self.assertEqual(
            evidence_of(GOOD, (CUT_WINDOW[0], ON_MS + SESSION_MS - 1_900)).withdrawn.group, 4
        )

    def test_the_cut_lies_in_the_window(self) -> None:
        # A short probe (6 s) whose session ended at 3.5 s, as early as the lag allows, read at 1.5 s, as early as the
        # session's end allows: the cut at 2.0 s is after the window, and the bounds of the session's end let it be.
        groups = ["fff", "fff", "ffwff", "fff"]
        self.reject(
            groups,
            "must lie in the window",
            (ON_MS - 300, ON_MS + 1_500),
            seconds=6,
            off_ms=ON_MS + 3_500,
        )
        self.assertEqual(
            evidence_of(
                groups, (ON_MS - 300, ON_MS + 3_800), seconds=6, off_ms=ON_MS + 3_500
            ).withdrawn.group,
            2,
        )

    def test_the_constants_leave_no_room_between_the_slack_and_the_cut(self) -> None:
        self.assertLess(runner.SESSION_SLACK_MS, runner.MIN_CUT_GROUP * runner.PERIOD_MS)
        self.assertLess(runner.GROUP_START_TOLERANCE_MS, runner.GROUP_GAP_MS)
        self.assertLess(runner.IN_GROUP_GAP_MS, runner.GROUP_GAP_MS)

    # ---- M3: a stall that merges two epoch timers gives the answers and no torn epoch.

    STALL_GROUPS = ["fff"] * 4 + ["ffwff"] + ["fff"] * 8
    #: What the real device gave when its timer for epoch 3 ran 600 ms late and the next on time (the review's record,
    #: tests/unit/gnss/gnss_interrupted_epoch_tests.cpp's stall case): group 3 holds two timers' queries (make, retire,
    #: make) at 3.6 s and 4.0 s, the cut group begins at 5.0 s, and the epoch the source withdrew the position from had
    #: nothing delivered, so nothing was torn.
    STALL = dict(
        starts={3: 3_600, **{g: 1000 * (g + 1) for g in range(4, 13)}},
        offsets={(3, 1): 400, (3, 2): 400},
        off_ms=ON_MS + 14_000,
    )

    def test_a_stall_that_merges_two_timers_is_no_cut(self) -> None:
        self.reject(self.STALL_GROUPS, "group 3 began +600 ms from its period's time", **self.STALL)

    def test_a_stall_inside_a_group_is_no_cut(self) -> None:
        # The epoch's own queries lie 400 ms apart, though its start is on time.
        self.reject(GOOD, "came 400 ms after the one before", offsets={(2, 1): 400, (2, 2): 400})
        self.reject(GOOD, "came 300 ms after the one before", offsets={(4, 3): 302, (4, 4): 303})

    def test_a_group_that_begins_late_or_early_is_no_cut(self) -> None:
        self.reject(GOOD, "group 2 began +450 ms", starts={2: 2_450})
        self.reject(GOOD, "group 5 began -450 ms", starts={5: 4_550, 6: 6_005})
        self.reject(GOOD, "group 1 began +450 ms", starts={1: 1_450})
        self.reject(GOOD, "group 5 began +500 ms", starts={5: 5_500, 6: 6_005})
        # Within the tolerance a timer that ran late is not a merge: the next group is a period after the power-on.
        self.assertEqual(evidence_of(GOOD, starts={2: 2_300}).withdrawn.group, 4)
        self.assertEqual(evidence_of(GOOD, starts={5: 5_390, 6: 6_005}).withdrawn.group, 4)

    def test_the_first_query_is_at_the_power_on(self) -> None:
        self.reject(
            GOOD, "after the power-on", offsets={(0, 0): 300, (0, 1): 301, (0, 2): 302, (0, 3): 303}
        )

    def test_the_epochs_after_the_cut_are_on_their_periods_too(self) -> None:
        self.reject(GOOD, "group 5 began +450 ms", starts={5: 5_450, 6: 6_005})


class ResultTests(unittest.TestCase):
    CUT = 4

    def problems(self, result: dict) -> list[str]:
        return runner.listener_problems(result, self.CUT)

    def test_a_listener_given_the_epochs_after_the_cut_and_nothing_of_it_is_accepted(self) -> None:
        self.assertEqual(self.problems(GOOD_RESULT), [])

    def test_the_leak_of_an_image_without_the_fix_is_named_first(self) -> None:
        problems = self.problems(LEAK_RESULT)
        self.assertTrue(problems[0].startswith("LEAK"))
        self.assertIn("nmea_altitude=True", problems[0])
        self.assertIn("nmea_speed=True", problems[0])
        for flag in ("nmea_altitude", "nmea_speed"):
            self.assertTrue(self.problems({**GOOD_RESULT, flag: True})[0].startswith("LEAK"))

    def test_a_probe_that_did_not_pass_is_a_problem(self) -> None:
        self.assertTrue(
            any(
                "did not pass" in problem
                for problem in self.problems({**GOOD_RESULT, "passed": False})
            )
        )
        self.assertTrue(
            any(
                "expectation" in problem
                for problem in self.problems({**GOOD_RESULT, "expect": "fine"})
            )
        )

    def test_a_listener_given_nothing_after_the_cut_is_a_problem(self) -> None:
        self.assertTrue(
            any(
                "no location arrived" in p
                for p in self.problems({**GOOD_RESULT, "fixes": self.CUT})
            )
        )
        self.assertTrue(
            any("no location arrived" in p for p in self.problems({**GOOD_RESULT, "fixes": None}))
        )
        self.assertTrue(
            any(
                "no sentences arrived" in p
                for p in self.problems({**GOOD_RESULT, "nmea_sentences": 6 * self.CUT})
            )
        )
        self.assertTrue(
            any(
                "no sentences arrived" in p
                for p in self.problems({**GOOD_RESULT, "nmea_sentences": "many"})
            )
        )
        self.assertEqual(
            self.problems(
                {**GOOD_RESULT, "fixes": self.CUT + 1, "nmea_sentences": 6 * self.CUT + 1}
            ),
            [],
        )

    def test_a_result_that_is_not_this_runs_is_refused(self) -> None:
        self.assertEqual(runner.parse_result(json.dumps(GOOD_RESULT), "gnss")["fixes"], 12)
        for text in ("", "not json", "[]", json.dumps({**GOOD_RESULT, "run_id": "other"})):
            with self.assertRaises(runner.Failure):
                runner.parse_result(text, "gnss")

    def test_a_missing_cut_fails_whatever_the_probe_says(self) -> None:
        passed, problems = runner.judge(
            None, "the host never took the position back", GOOD_RESULT, self.CUT
        )
        self.assertFalse(passed)
        self.assertEqual(problems, ["NO CUT: the host never took the position back"])
        passed, problems = runner.judge(None, "gone", LEAK_RESULT, self.CUT)
        self.assertFalse(passed)
        self.assertEqual(problems[0], "NO CUT: gone")
        self.assertTrue(problems[1].startswith("LEAK"))
        self.assertEqual(runner.judge(evidence_of(GOOD), None, GOOD_RESULT, self.CUT), (True, []))
        passed, problems = runner.judge(evidence_of(GOOD), None, LEAK_RESULT, self.CUT)
        self.assertFalse(passed)
        self.assertTrue(problems[0].startswith("LEAK"))


class FakeProcess:
    def poll(self):
        return None


class RunProbeTests(unittest.TestCase):
    """The probe's launch against a scripted guest: a result the probe's files held before is not this run's."""

    class Guest:
        def __init__(self, reads: list[str], remove_status: int = 0) -> None:
            self.calls: list[tuple] = []
            self.reads = list(reads)
            self.remove_status = remove_status

        def adb_run(self, *arguments, timeout=0):
            self.calls.append(arguments)
            if arguments[0] == "exec-out":
                text = self.reads.pop(0) if self.reads else ""
                return mock.Mock(returncode=0 if text else 1, stdout=text)
            if arguments[0] == "shell" and " rm " in arguments[1]:
                return mock.Mock(returncode=self.remove_status, stdout="")
            return mock.Mock(returncode=0, stdout="")

        def shell(self, command, timeout=0):
            self.calls.append(("shell", command))
            return ""

        def alive(self) -> None:
            pass

    def run_probe(self, guest: "RunProbeTests.Guest", run_id: str):
        with mock.patch.object(runner.time, "sleep"):
            return runner.run_probe(guest, run_id, 14)

    def test_the_result_of_an_earlier_run_is_removed_before_the_probe_starts(self) -> None:
        stale = json.dumps({**GOOD_RESULT, "run_id": "gnss"})
        fresh = json.dumps({**GOOD_RESULT, "run_id": "gnss-0123456789ab", "fixes": 15})
        guest = self.Guest([stale, stale, fresh])
        result, window = self.run_probe(guest, "gnss-0123456789ab")
        self.assertEqual(result["fixes"], 15)
        self.assertLessEqual(window[0], window[1])
        removal = [call for call in guest.calls if call[0] == "shell" and " rm " in call[1]]
        self.assertEqual(len(removal), 1)
        self.assertIn("files/result.json", removal[0][1])
        start = next(
            index
            for index, call in enumerate(guest.calls)
            if call[0] == "shell" and call[1].startswith("am start")
        )
        self.assertLess(guest.calls.index(removal[0]), start)
        self.assertIn("--es run_id gnss-0123456789ab", guest.calls[start][1])
        # The stale file was read twice and not taken.
        self.assertEqual(sum(1 for call in guest.calls if call[0] == "exec-out"), 3)

    def test_a_result_that_cannot_be_removed_stops_the_run(self) -> None:
        guest = self.Guest([], remove_status=1)
        with self.assertRaises(runner.Failure) as caught:
            self.run_probe(guest, "gnss-0123456789ab")
        self.assertIn("could not be removed", str(caught.exception))
        self.assertFalse(
            any(call[0] == "shell" and str(call[1]).startswith("am start") for call in guest.calls)
        )

    def test_run_ids_are_unique_to_a_run(self) -> None:
        ids = {runner.new_run_id() for _ in range(50)}
        self.assertEqual(len(ids), 50)
        for run_id in ids:
            self.assertRegex(run_id, r"^gnss-[0-9a-f]{12}$")


class RunTests(unittest.TestCase):
    """The whole run against a scripted guest: the record is the launcher log, the probe's answer is canned."""

    def setUp(self) -> None:
        # The wait for the receiver's power-off is not the test's to take.
        patcher = mock.patch.object(runner, "CLOSE_WAIT_SECONDS", 0.2)
        patcher.start()
        self.addCleanup(patcher.stop)

    def run_main(
        self,
        groups: list[str] | None,
        result: dict,
        window=CUT_WINDOW,
        extra=(),
        power_off=True,
        lines: list[str] | None = None,
    ):
        with tempfile.TemporaryDirectory() as directory:
            apk = Path(directory) / "probe.apk"
            apk.write_bytes(b"apk")

            def start(options, adb, private):
                log = private / "launcher.log"
                record = (
                    lines
                    if lines is not None
                    else (lines_for(groups, power_off=power_off) if groups else [])
                )
                log.write_text("launcher banner\n" + ("\n".join(record) + "\n" if record else ""))
                return runner.Guest(adb, "127.0.0.1:1", FakeProcess(), log)

            out, err = io.StringIO(), io.StringIO()
            with (
                mock.patch.object(runner, "start_guest", side_effect=start) as started,
                mock.patch.object(runner, "prepare_probe") as prepared,
                mock.patch.object(runner, "run_probe", return_value=(result, window)) as probed,
                mock.patch.object(
                    runner, "probe_lifecycle", return_value=["1795783063.1 wm_create_activity"]
                ),
                mock.patch.object(runner.boot_android, "disconnect_adb") as disconnected,
                mock.patch.object(runner.boot_android, "stop_guest") as stopped,
                contextlib.redirect_stdout(out),
                contextlib.redirect_stderr(err),
            ):
                status = runner.main(["--emulator", "launcher", "--probe-apk", str(apk), *extra])
            # Whatever the answer, the guest is booted, probed and stopped once: nothing retries.
            self.assertEqual(
                (started.call_count, prepared.call_count, probed.call_count), (1, 1, 1)
            )
            self.assertEqual((disconnected.call_count, stopped.call_count), (1, 1))
            self.run_ids = [call.args[1] for call in probed.call_args_list]
            return status, out.getvalue(), err.getvalue()

    def test_a_cut_that_landed_and_a_clean_listener_passes(self) -> None:
        status, out, _ = self.run_main(GOOD, GOOD_RESULT)
        self.assertEqual(status, 0, out)
        self.assertIn("cut: the receiver's last power session", out)
        self.assertIn("PASS:", out)
        self.assertNotIn("FAIL", out)

    def test_each_run_gives_its_probe_launch_an_id_of_its_own(self) -> None:
        self.run_main(GOOD, GOOD_RESULT)
        first = self.run_ids[0]
        self.run_main(GOOD, GOOD_RESULT)
        self.assertNotEqual(first, self.run_ids[0])
        for run_id in (first, self.run_ids[0]):
            self.assertRegex(run_id, r"^gnss-[0-9a-f]{12}$")

    def test_the_leak_of_an_image_without_the_fix_fails_with_the_probes_own_lines(self) -> None:
        status, out, _ = self.run_main(GOOD, LEAK_RESULT)
        self.assertEqual(status, 1)
        self.assertIn('"nmea_altitude": true', out)
        self.assertIn('"nmea_speed": true', out)
        self.assertIn("FAIL: LEAK", out)
        self.assertNotIn("PASS", out)
        # The cut did land, so the leak is the only failure.
        self.assertEqual(out.count("FAIL:"), 2)  # the leak and the probe's own "did not pass"
        self.assertIn("cut: the receiver's last power session", out)

    def test_a_clean_listener_without_a_record_of_the_cut_is_never_a_pass(self) -> None:
        for groups in (None, ["fff"] * 14, ["fff"] * 4 + ["ffwfff"] + ["fff"] * 9):
            status, out, _ = self.run_main(groups, GOOD_RESULT)
            self.assertEqual(status, 1, groups)
            self.assertIn("FAIL: NO CUT", out)
            self.assertNotIn("PASS", out)

    def test_a_clean_listener_over_a_stall_is_never_a_pass(self) -> None:
        status, out, _ = self.run_main(
            CutEvidenceTests.STALL_GROUPS,
            GOOD_RESULT,
            lines=lines_for(CutEvidenceTests.STALL_GROUPS, **CutEvidenceTests.STALL),
        )
        self.assertEqual(status, 1)
        self.assertIn("FAIL: NO CUT: group 3 began +600 ms", out)
        self.assertNotIn("PASS", out)

    def test_a_clean_listener_after_an_earlier_session_that_cut_is_never_a_pass(self) -> None:
        window = (ON_MS - 12_000, CUT_WINDOW[1])
        record = lines_for(
            ["ffff", "fff", "fff", "fff", "ffwff", "fff", "fff"], ON_MS - 11_000, ON_MS - 3_100
        ) + lines_for(GOOD)
        status, out, _ = self.run_main(None, GOOD_RESULT, window=window, lines=record)
        self.assertEqual(status, 1)
        self.assertIn("FAIL: NO CUT: the receiver's power session", out)
        self.assertNotIn("PASS", out)

    def test_a_session_still_open_when_the_record_is_read_is_never_a_pass(self) -> None:
        status, out, _ = self.run_main(GOOD, GOOD_RESULT, power_off=False)
        self.assertEqual(status, 1)
        self.assertIn("FAIL: NO CUT: the receiver's last power session had not ended", out)

    def test_the_probes_lifecycle_events_are_listed_for_the_reader_only(self) -> None:
        events = "\n".join(
            [
                f"1795783062.100  500  500 I wm_create_activity: [0,1,2,3,{runner.PACKAGE}/.LocationActivity,x]",
                "1795783062.200  500  500 I wm_create_activity: [0,1,2,3,com.example.other/.Main,x]",
                f"1795783071.100  500  500 I wm_relaunch_activity: [0,1,2,3,{runner.PACKAGE}/.LocationActivity,x]",
                f"1795783071.300  500  500 I am_proc_start: [0,1,2,{runner.PACKAGE},x]",
            ]
        )
        guest = runner.Guest("adb", "127.0.0.1:1", FakeProcess(), Path("log"))
        done = mock.Mock(stdout=events, returncode=0)
        with mock.patch.object(guest, "adb_run", return_value=done):
            lines = runner.probe_lifecycle(guest)
        self.assertEqual(len(lines), 2)
        self.assertIn("wm_relaunch_activity", lines[1])
        with mock.patch.object(
            guest, "adb_run", side_effect=runner.subprocess.TimeoutExpired("adb", 30)
        ):
            self.assertEqual(runner.probe_lifecycle(guest), [])

    def test_the_record_is_read_again_until_the_session_has_ended(self) -> None:
        # The probe's removal of its listeners reaches the host a moment after the result is written.
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "launcher.log"
            log.write_text("\n".join(lines_for(GOOD, power_off=False)) + "\n")
            guest = runner.Guest("adb", "127.0.0.1:1", FakeProcess(), log)
            reads = []
            real = Path.read_text

            def read_text(path, *args, **kwargs):
                text = real(path, *args, **kwargs)
                if path == log:
                    reads.append(len(text))
                    if len(reads) == 2:
                        log.write_text(
                            text + f"GNSS test source: power off at {ON_MS + 10_000} ms\n"
                        )
                return text

            with (
                mock.patch.object(Path, "read_text", read_text),
                mock.patch.object(runner.time, "sleep"),
            ):
                sessions = runner.read_record(guest, ON_MS - 1)
            self.assertEqual(len(reads), 3)
            self.assertEqual(sessions[-1].off_ms, ON_MS + 10_000)

    def test_a_cut_outside_the_probes_window_is_never_a_pass(self) -> None:
        status, out, _ = self.run_main(GOOD, GOOD_RESULT, window=(ON_MS + 100_000, ON_MS + 120_000))
        self.assertEqual(status, 1)
        self.assertIn("FAIL: NO CUT", out)

    def test_the_cut_group_is_passed_to_the_source_and_to_the_judgement(self) -> None:
        self.assertEqual(
            runner.location_argument(4), "--location=interrupted:35.6895,139.6917,40,2,90,4"
        )
        self.assertEqual(
            runner.location_argument(7), "--location=interrupted:35.6895,139.6917,40,2,90,7"
        )
        late = ["fff"] * 6 + ["ffwff"] + ["fff"] * 7
        status, out, _ = self.run_main(
            late, GOOD_RESULT, extra=["--cut-group", "6", "--seconds", "14"]
        )
        self.assertEqual(status, 0, out)
        # A source that cut elsewhere than it was asked to is no cut.
        status, out, _ = self.run_main(late, GOOD_RESULT)
        self.assertEqual(status, 1)
        self.assertIn("not the group 4 the source was given", out)


class ArgumentTests(unittest.TestCase):
    def main_with(self, *arguments: str) -> tuple[int, str]:
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            return runner.main(list(arguments)), err.getvalue()

    def test_the_probe_is_required(self) -> None:
        status, message = self.main_with("--emulator", "launcher")
        self.assertEqual(status, 2)
        self.assertIn("--probe-apk", message)
        status, _ = self.main_with(
            "--emulator", "launcher", "--probe-apk", "/nonexistent/probe.apk"
        )
        self.assertEqual(status, 2)

    def test_a_run_that_cannot_contain_the_cut_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            apk = Path(directory) / "probe.apk"
            apk.write_bytes(b"apk")
            for extra in (
                ["--cut-group", "1"],
                ["--cut-group", "10", "--seconds", "12"],
                ["--cpus", "0"],
            ):
                status, _ = self.main_with(
                    "--emulator", "launcher", "--probe-apk", str(apk), *extra
                )
                self.assertEqual(status, 2, extra)


class ContractTests(unittest.TestCase):
    """The names the runner shares with the probe application and the source."""

    def test_the_probe_is_the_one_the_runner_starts(self) -> None:
        manifest = MANIFEST.read_text()
        self.assertIn(f'package="{runner.PACKAGE}"', manifest)
        activity = ACTIVITY.read_text()
        self.assertIn("class LocationActivity", activity)
        self.assertEqual(runner.ACTIVITY, f"{runner.PACKAGE}/.LocationActivity")
        for permission in runner.PERMISSIONS:
            self.assertIn(permission, manifest)

    def test_the_extras_and_the_result_fields_exist_in_the_probe(self) -> None:
        activity = ACTIVITY.read_text()
        for extra in ("expect", "lat", "lon", "seconds", "run_id"):
            self.assertIn(f'"{extra}"', activity)
        for field in (
            "run_id",
            "expect",
            "passed",
            "fixes",
            "nmea_sentences",
            "nmea_altitude",
            "nmea_speed",
            "nmea_sample",
            "min_accuracy",
            "gga_qualities",
        ):
            self.assertIn(f'.put("{field}"', activity)
        # The probe starts afresh at a begin and deletes the result of the run before it.
        self.assertIn('new File(getFilesDir(), "result.json").delete()', activity)

    def test_the_fix_the_source_is_given_is_the_one_the_probe_expects(self) -> None:
        argument = runner.location_argument(runner.DEFAULT_CUT_GROUP)
        fields = argument.removeprefix("--location=interrupted:").split(",")
        self.assertEqual(
            [float(field) for field in fields[:5]],
            [runner.LATITUDE, runner.LONGITUDE, runner.ALTITUDE, runner.SPEED, runner.COURSE],
        )
        self.assertEqual(int(fields[5]), runner.DEFAULT_CUT_GROUP)
        self.assertGreater(runner.ALTITUDE, 0)
        self.assertGreater(runner.SPEED, 0)

    def test_the_gap_that_separates_epochs_is_the_sources(self) -> None:
        header = (REPOSITORY / "darwin/device/gnss/test_source.hpp").read_text()
        self.assertIn(f"groupGapNs = {runner.GROUP_GAP_MS}'000'000", header)
        self.assertIn(f"defaultCutGroup = {runner.DEFAULT_CUT_GROUP}", header)

    def test_the_period_is_the_devices(self) -> None:
        header = (REPOSITORY / "darwin/device/gnss/virtio_gnss_device.hpp").read_text()
        self.assertIn("period {std::chrono::seconds(1)}", header)
        self.assertEqual(runner.PERIOD_MS, 1000)


if __name__ == "__main__":
    unittest.main()
