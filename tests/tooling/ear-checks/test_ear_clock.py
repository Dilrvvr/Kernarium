#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Step times and the recorder's media time line up, and the video gate is checkable.

The logs here are synthetic: a tone at a known media time must land in the
window of the step that caused it, and a gate that stayed open while another
application was in front must be reported.
"""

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


def step(name: str, start: float, done: float, front: str | None = None) -> dict:
    return {
        "step": name,
        "t_push_start_mono_ns": at(start),
        "t_push_done_mono_ns": at(done),
        "t_reply_mono_ns": at(done),
        "front": front,
    }


STEPS = [
    step("settings", 1.0, 1.5, SETTINGS),
    step("launch", 2.0, 2.5, ANDARIUM),
    step("tap", 6.0, 6.2),
    step("leave", 9.0, 9.4, SETTINGS),
]


def capture(*gates: tuple[float, bool], end: float | None = 12.0) -> list[dict]:
    records: list[dict] = [
        {"kind": "start", "host_ns": at(0), "audio_first_pts_ns": at(0), "sample_rate": RATE}
    ]
    records += [{"kind": "gate", "host_ns": at(t), "open": opened} for t, opened in gates]
    if end is not None:
        records.append({"kind": "end", "host_ns": at(end)})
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

    def test_a_run_of_steps_spans_its_first_window_to_its_last(self) -> None:
        window = ear_clock.window_for(STEPS, capture(), "launch", "tap")
        self.assertEqual((window.start_ns, window.end_ns), (at(2.4), at(9.0)))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(STEPS, capture(), "tap", "launch")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(STEPS, capture(), "nope")


class SliceTests(unittest.TestCase):
    def setUp(self) -> None:
        # Sound at 3-4 s and at 10-11 s of the capture.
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

    def test_a_shifted_start_lands_in_the_wrong_window(self) -> None:
        """The offset is what the alignment is for: shift it and the tone moves steps."""
        late = ear_clock.ClockMap(T0 + 4 * NS, RATE)
        launch = next(w for w in ear_clock.causal_windows(STEPS, at(12.0)) if w.step == "launch")
        clip = ear_clock.slice_clip(self.audio, late, launch)
        self.assertEqual(ear_audio.gate(clip).status, "CAPTURE_SILENT")

    def test_a_window_outside_the_recording_is_refused(self) -> None:
        window = ear_clock.Window("late", at(100), at(101))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.slice_clip(self.audio, self.clock, window)

    def test_a_capture_without_a_start_record_cannot_be_mapped(self) -> None:
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.ClockMap.from_capture([{"kind": "end", "host_ns": 1}])


class GateTests(unittest.TestCase):
    ALLOWED = {ANDARIUM}

    def problems(self, records: list[dict]) -> list[str]:
        return ear_clock.verify_gate(records, STEPS, self.ALLOWED)

    def test_video_kept_only_while_andarium_was_in_front_passes(self) -> None:
        self.assertEqual(self.problems(capture((2.6, True), (8.9, False))), [])

    def test_video_with_no_gate_at_all_passes(self) -> None:
        self.assertEqual(self.problems(capture()), [])

    def test_a_gate_open_while_settings_was_in_front_is_reported(self) -> None:
        self.assertEqual(len(self.problems(capture((1.6, True), (1.9, False)))), 1)

    def test_a_gate_still_open_when_settings_came_to_the_front_is_reported(self) -> None:
        self.assertEqual(len(self.problems(capture((2.6, True), (9.5, False)))), 1)

    def test_a_gate_opened_before_the_app_was_in_front_is_reported(self) -> None:
        self.assertEqual(len(self.problems(capture((2.1, True), (8.0, False)))), 1)

    def test_an_open_gate_with_no_end_of_capture_is_an_error(self) -> None:
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.gate_intervals(capture((2.6, True), end=None))
        self.assertEqual(
            self.problems(capture((2.6, True), end=None)), ["the capture has no end record"]
        )

    def test_the_end_of_capture_closes_a_gate_left_open(self) -> None:
        self.assertEqual(
            ear_clock.gate_intervals(capture((2.6, True), end=8.0)), [(at(2.6), at(8.0))]
        )

    def test_front_spans_are_conservative_at_both_ends(self) -> None:
        spans = ear_clock.front_intervals(STEPS, at(12.0))
        self.assertIn((ANDARIUM, at(2.5), at(9.0)), spans)
        self.assertIn((SETTINGS, at(1.5), at(2.0)), spans)


class CommandLineTests(unittest.TestCase):
    def test_slice_writes_the_clip_and_verify_gate_sets_the_exit_status(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            (root / "capture.jsonl").write_text(
                "\n".join(json.dumps(r) for r in capture((2.6, True), (8.9, False))) + "\n"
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
                        str(root / "clip.wav"),
                    ]  # fmt: skip
                )
            self.assertEqual(code, 0)
            self.assertAlmostEqual(json.loads(out.getvalue())["seconds"], 3.6, places=1)
            self.assertEqual(ear_audio.gate(ear_audio.read_wav(root / "clip.wav")).status, "OK")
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
                    ]  # fmt: skip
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
                    ]  # fmt: skip
                )
            self.assertEqual((ok, bad), (0, 1))


class SharedClockTests(unittest.TestCase):
    @unittest.skipUnless(hasattr(time, "CLOCK_UPTIME_RAW"), "the recorder's clock is a macOS one")
    def test_the_driver_clock_ticks_with_the_recorders_uptime_clock(self) -> None:
        # The recorder stamps its log with CLOCK_UPTIME_RAW; the driver uses time.monotonic_ns.
        for _ in range(3):
            before = time.monotonic_ns()
            uptime = time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)
            after = time.monotonic_ns()
            self.assertLessEqual(before - 1_000_000, uptime)
            self.assertLessEqual(uptime, after + 1_000_000)


if __name__ == "__main__":
    unittest.main()
