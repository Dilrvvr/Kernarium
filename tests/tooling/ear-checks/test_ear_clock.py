#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Step times and media time line up strictly, and video gates need device proof at both ends."""

from __future__ import annotations

import array
import contextlib
import io
import json
import math
import sys
import tempfile
import time
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[3] / "tools" / "ear-checks"
sys.path.insert(0, str(TOOLS))
import ear_audio  # noqa: E402
import ear_clock  # noqa: E402

NS = 1_000_000_000
T0 = 5_000 * NS  # the clock time of the capture's first audio sample
RATE = 16000
ANDARIUM = "com.imxieyi.andarium"
SETTINGS = "com.apple.Preferences"


def at(seconds: float) -> int:
    return T0 + round(seconds * NS)


def probe(
    bundle: str, t_start: float, t_done: float | None = None, state: int = 4, ok: bool = True
) -> dict:
    td = t_start + 0.1 if t_done is None else t_done
    return {
        "bundle": bundle,
        "ok": ok,
        "state": state,
        "t_start_mono_ns": at(t_start),
        "t_done_mono_ns": at(td),
        "accepted": ok and state == 4 and td - t_start <= 5.0,
    }


def step(
    name: str,
    start: float,
    done: float,
    front: str | None = None,
    *,
    ok: bool = True,
    probes: list[dict] | None = None,
    run_id: str = "run-1",
) -> dict:
    return {
        "step": name,
        "ok": ok,
        "run_id": run_id,
        "t_push_start_mono_ns": at(start),
        "t_push_done_mono_ns": at(done),
        "t_reply_mono_ns": at(done),
        "front": front,
        "front_probes": probes or [],
    }


STEPS = [
    step("settings", 1.0, 1.5, SETTINGS),
    step("launch", 2.0, 2.5, ANDARIUM, probes=[probe(ANDARIUM, 2.5)]),
    step("tap", 6.0, 6.2, probes=[probe(ANDARIUM, 6.0)]),
    step("leave", 9.0, 9.4, SETTINGS, probes=[probe(ANDARIUM, 9.0)]),
]


def capture(
    *gates: tuple[float, bool] | tuple[float, bool, bool],
    end: float | None = 12.0,
    reason: str = "stop",
    incomplete: bool = False,
    run_id: str = "run-1",
) -> list[dict]:
    records: list[dict] = [
        {
            "kind": "start",
            "host_ns": at(0),
            "audio_first_pts_ns": at(0),
            "sample_rate": RATE,
            "run_id": run_id,
        }
    ]
    for item in gates:
        if len(item) == 2:
            t, opened = item
            records.append({"kind": "gate", "host_ns": at(t), "open": opened})
        else:
            t, opened, kept_seg = item
            records.append(
                {"kind": "gate", "host_ns": at(t), "open": opened, "kept_segment": kept_seg}
            )
    if end is not None:
        records.append(
            {"kind": "end", "host_ns": at(end), "reason": reason, "incomplete": incomplete}
        )
    return records


def tone_between(first: float, last: float, total: float = 12.0) -> ear_audio.Audio:
    samples = array.array("d", [0.0]) * round(total * RATE)
    for n in range(round(first * RATE), round(last * RATE)):
        samples[n] = 0.3 * math.sin(2 * math.pi * 400 * n / RATE)
    return ear_audio.Audio(RATE, samples)


class WindowTests(unittest.TestCase):
    def test_a_window_runs_from_just_before_the_push_returned_to_the_next_push(self) -> None:
        windows = ear_clock.causal_windows(STEPS, end_ns=at(12.0))
        launch = next(w for w in windows if w.step == "launch")
        self.assertEqual((launch.start_ns, launch.end_ns), (at(2.5 - 0.1), at(6.0)))
        last = windows[-1]
        self.assertEqual((last.step, last.end_ns), ("leave", at(12.0)))

    def test_the_last_step_needs_the_end_of_the_capture(self) -> None:
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.causal_windows(STEPS)

    def test_a_record_without_times_is_refused(self) -> None:
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.causal_windows([{"step": "x"}], end_ns=1)

    def test_failed_step_incomplete_capture_and_mismatched_run_id_are_refused(self) -> None:
        bad_steps = [dict(STEPS[1], ok=False), STEPS[2]]
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(bad_steps, capture(), "launch", "tap")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(STEPS, capture(reason="aborted", incomplete=True), "launch", "tap")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(STEPS, capture(run_id="other-run"), "launch", "tap")

    def test_a_run_of_steps_spans_its_first_window_to_its_last(self) -> None:
        window = ear_clock.window_for(STEPS, capture(), "launch", "tap")
        self.assertEqual((window.start_ns, window.end_ns), (at(2.4), at(9.0)))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(STEPS, capture(), "tap", "launch")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(STEPS, capture(), "nope")


class SliceTests(unittest.TestCase):
    def setUp(self) -> None:
        self.audio = ear_audio.concat(
            [tone_between(3.0, 4.0, 5.0), ear_audio.silence(2.0, RATE), tone_between(0.0, 1.0, 5.0)]
        )
        self.clock = ear_clock.ClockMap.from_capture(capture())

    def test_media_time_and_clock_time_convert_both_ways(self) -> None:
        self.assertAlmostEqual(self.clock.media_seconds(at(3.25)), 3.25)
        self.assertEqual(self.clock.host_ns(3.25), at(3.25))

    def test_the_clip_of_a_step_holds_the_sound_that_step_caused_and_no_other(self) -> None:
        windows = {w.step: w for w in ear_clock.causal_windows(STEPS, at(12.0))}
        launch = ear_clock.slice_clip(self.audio, self.clock, windows["launch"])
        self.assertEqual(len(ear_audio.speech_bursts(launch)), 1)
        self.assertEqual(ear_audio.gate(launch).status, "OK")
        settings = ear_clock.slice_clip(self.audio, self.clock, windows["settings"])
        self.assertEqual(ear_audio.gate(settings).status, "CAPTURE_SILENT")

    def test_sample_rate_mismatch_and_truncated_audio_are_refused(self) -> None:
        wrong_rate = ear_clock.ClockMap(T0, 48000)
        window = ear_clock.Window("launch", at(2.4), at(6.0))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.slice_clip(self.audio, wrong_rate, window)
        too_long = ear_clock.Window("big", at(0.0), at(14.0))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.slice_clip(self.audio, self.clock, too_long)

    def test_a_shifted_start_lands_in_the_wrong_window(self) -> None:
        earlier = ear_clock.ClockMap(T0 - 6 * NS, RATE)
        launch = next(w for w in ear_clock.causal_windows(STEPS, at(12.0)) if w.step == "launch")
        clip = ear_clock.slice_clip(self.audio, earlier, launch)
        self.assertEqual(ear_audio.gate(clip).status, "CAPTURE_SILENT")
        late = ear_clock.ClockMap(T0 + 4 * NS, RATE)
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.slice_clip(self.audio, late, launch)

    def test_a_window_outside_the_recording_is_refused(self) -> None:
        window = ear_clock.Window("late", at(100), at(101))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.slice_clip(self.audio, self.clock, window)

    def test_a_capture_without_a_start_record_cannot_be_mapped(self) -> None:
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.ClockMap.from_capture([{"kind": "end", "host_ns": 1}])


class GateTests(unittest.TestCase):
    ALLOWED = {ANDARIUM}

    def problems(self, records: list[dict], steps: list[dict] = STEPS) -> list[str]:
        return ear_clock.verify_gate(records, steps, self.ALLOWED)

    def test_video_kept_inside_device_proven_probes_passes(self) -> None:
        self.assertEqual(self.problems(capture((2.8, True), (8.9, False, True))), [])

    def test_planned_front_without_device_probes_fails(self) -> None:
        planned_only = [
            step("launch", 2.0, 2.5, ANDARIUM, probes=[]),
            step("leave", 9.0, 9.4, SETTINGS, probes=[]),
        ]
        self.assertTrue(self.problems(capture((2.8, True), (8.9, False, True)), planned_only))

    def test_uninterrupted_gate_across_failed_or_missing_probe_fails(self) -> None:
        bad_middle = [
            step("launch", 2.0, 2.5, ANDARIUM, probes=[probe(ANDARIUM, 2.5)]),
            step("pad", 2.5, 16.5, probes=[probe(ANDARIUM, 6.5, state=3, ok=True)]),
            step("stop", 16.5, 16.6, probes=[probe(ANDARIUM, 16.5)]),
        ]
        self.assertTrue(self.problems(capture((2.8, True), (16.5, False, True)), bad_middle))

    def test_dropped_segment_is_ignored_by_verify_gate(self) -> None:
        self.assertEqual(self.problems(capture((1.0, True), (2.0, False, False))), [])

    def test_video_with_no_gate_at_all_passes(self) -> None:
        self.assertEqual(self.problems(capture()), [])

    def test_a_gate_open_while_settings_was_in_front_is_reported(self) -> None:
        self.assertEqual(len(self.problems(capture((1.6, True), (1.9, False)))), 1)

    def test_a_gate_still_open_when_settings_came_to_the_front_is_reported(self) -> None:
        self.assertEqual(len(self.problems(capture((2.8, True), (9.5, False)))), 1)

    def test_a_gate_opened_before_the_app_was_in_front_is_reported(self) -> None:
        self.assertEqual(len(self.problems(capture((2.1, True), (8.0, False)))), 1)

    def test_an_open_gate_with_no_end_of_capture_is_an_error(self) -> None:
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.gate_intervals(capture((2.8, True), end=None))
        self.assertEqual(
            self.problems(capture((2.8, True), end=None)), ["the capture has no end record"]
        )

    def test_the_end_of_capture_closes_a_gate_left_open(self) -> None:
        self.assertEqual(
            ear_clock.gate_intervals(capture((2.8, True), end=8.0)), [(at(2.8), at(8.0))]
        )

    def test_proven_front_intervals_require_both_ends_and_timely_probes(self) -> None:
        spans = ear_clock.proven_front_intervals(STEPS, self.ALLOWED)
        self.assertEqual(spans, [(ANDARIUM, at(2.5), at(9.0))])
        # Late probe breaks the chain.
        late = [
            step("launch", 2.0, 2.5, ANDARIUM, probes=[probe(ANDARIUM, 2.5)]),
            step("leave", 9.0, 15.0, SETTINGS, probes=[probe(ANDARIUM, 9.0, t_done=15.0)]),
        ]
        self.assertEqual(ear_clock.proven_front_intervals(late, self.ALLOWED), [])


class CommandLineTests(unittest.TestCase):
    def test_slice_invalidates_prior_clip_on_failure_and_writes_0600(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "capture.jsonl").write_text(
                "\n".join(json.dumps(r) for r in capture((2.8, True), (8.9, False, True))) + "\n"
            )
            (root / "events.jsonl").write_text("\n".join(json.dumps(r) for r in STEPS) + "\n")
            audio = ear_audio.concat(
                [
                    tone_between(3.0, 4.0, 5.0),
                    ear_audio.silence(2.0, RATE),
                    tone_between(0.0, 1.0, 5.0),
                ]
            )
            ear_audio.write_wav(root / "audio.wav", audio)
            out_clip = root / "clip.wav"
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = ear_clock.main(
                    [
                        "slice",
                        "--capture",
                        str(root / "capture.jsonl"),
                        "--events",
                        str(root / "events.jsonl"),
                        "--audio",
                        str(root / "audio.wav"),
                        "--step",
                        "launch",
                        "--out",
                        str(out_clip),
                    ]
                )
            self.assertEqual(code, 0)
            self.assertTrue(out_clip.exists())
            self.assertEqual(out_clip.stat().st_mode & 0o777, 0o600)
            # Failed slice with missing audio MUST remove the stale clip!
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                bad_rc = ear_clock.main(
                    [
                        "slice",
                        "--capture",
                        str(root / "capture.jsonl"),
                        "--events",
                        str(root / "events.jsonl"),
                        "--audio",
                        str(root / "missing.wav"),
                        "--step",
                        "launch",
                        "--out",
                        str(out_clip),
                    ]
                )
            self.assertEqual(bad_rc, 2)
            self.assertFalse(out_clip.exists())
            with contextlib.redirect_stdout(io.StringIO()):
                ok = ear_clock.main(
                    [
                        "verify-gate",
                        "--capture",
                        str(root / "capture.jsonl"),
                        "--events",
                        str(root / "events.jsonl"),
                        "--allow",
                        ANDARIUM,
                    ]
                )
                bad = ear_clock.main(
                    [
                        "verify-gate",
                        "--capture",
                        str(root / "capture.jsonl"),
                        "--events",
                        str(root / "events.jsonl"),
                        "--allow",
                        "com.example.other",
                    ]
                )
            self.assertEqual((ok, bad), (0, 1))


class SharedClockTests(unittest.TestCase):
    @unittest.skipUnless(hasattr(time, "CLOCK_UPTIME_RAW"), "the recorder's clock is a macOS one")
    def test_the_driver_clock_ticks_with_the_recorders_uptime_clock(self) -> None:
        for _ in range(3):
            before = time.monotonic_ns()
            uptime = time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)
            after = time.monotonic_ns()
            self.assertLessEqual(before - 1_000_000, uptime)
            self.assertLessEqual(uptime, after + 1_000_000)


if __name__ == "__main__":
    unittest.main()
