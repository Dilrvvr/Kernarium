#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Step times and media time align strictly, verified by recorder digest and matching stop."""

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
import ear_driver  # noqa: E402

NS = 1_000_000_000
T0 = 5_000 * NS
RATE = 16000
ANDARIUM = "com.imxieyi.andarium"
FAKE_DIGEST = "a" * 64


def at(seconds: float) -> int:
    return T0 + round(seconds * NS)


def step(
    name: str,
    start: float,
    done: float,
    front: str | None = None,
    *,
    kind: str = "kit",
    op: str | None = None,
    ok: bool = True,
    cleanup: bool = False,
    run_id: str = "run-1",
    front_verified: bool | None = None,
    reply: str = "",
) -> dict:
    rec: dict = {
        "step": name,
        "kind": kind,
        "op": op or kind,
        "ok": ok,
        "cleanup": cleanup,
        "run_id": run_id,
        "t_push_start_mono_ns": at(start),
        "t_push_done_mono_ns": at(done),
        "t_reply_mono_ns": at(done),
        "front": front,
        "reply": reply,
    }
    if front_verified is not None:
        rec["front_verified"] = front_verified
    return rec


def make_steps(
    *,
    stop_ok: bool = True,
    stop_run_id: str = "run-1",
    stop_digest: str = FAKE_DIGEST,
    include_stop: bool = True,
    front_verified: bool | None = True,
) -> list[dict]:
    items = [
        step("recorder-start", 0.5, 0.8, kind="recorder", op="start"),
        step("launch", 2.0, 2.5, ANDARIUM, front_verified=front_verified),
        step("tap", 6.0, 6.2, front_verified=front_verified),
        step("pad", 9.0, 9.4, kind="pad", front_verified=front_verified),
    ]
    if include_stop:
        items.append(
            step(
                "recorder-stop",
                11.0,
                11.2,
                kind="recorder",
                op="stop",
                ok=stop_ok,
                run_id=stop_run_id,
                reply=json.dumps(
                    {
                        "ok": stop_ok,
                        "reason": "stop" if stop_ok else "control_lost",
                        "incomplete": not stop_ok,
                        "run_id": stop_run_id,
                        "audio_sha256": stop_digest,
                    }
                ),
            )
        )
    return items


def capture(
    *,
    end: float | None = 12.0,
    ok: bool = True,
    reason: str = "stop",
    incomplete: bool = False,
    run_id: str = "run-1",
    audio_sha256: str | None = FAKE_DIGEST,
    manual: bool = False,
) -> list[dict]:
    start_rec: dict = {
        "kind": "start",
        "host_ns": at(0),
        "audio_first_pts_ns": at(0),
        "sample_rate": RATE,
        "run_id": run_id,
    }
    if manual:
        start_rec["manual"] = True
    records: list[dict] = [start_rec]
    if end is not None:
        end_rec: dict = {
            "kind": "end",
            "host_ns": at(end),
            "ok": ok,
            "reason": reason,
            "incomplete": incomplete,
            "run_id": run_id,
        }
        if audio_sha256 is not None:
            end_rec["audio_sha256"] = audio_sha256
        if manual:
            end_rec["manual"] = True
        records.append(end_rec)
    return records


def tone_between(first: float, last: float, total: float = 12.0) -> ear_audio.Audio:
    samples = array.array("d", [0.0]) * round(total * RATE)
    for n in range(round(first * RATE), round(last * RATE)):
        samples[n] = 0.3 * math.sin(2 * math.pi * 400 * n / RATE)
    return ear_audio.Audio(RATE, samples)


class SharedConstantTests(unittest.TestCase):
    def test_freshness_constant_is_shared_from_ear_driver(self) -> None:
        self.assertIs(ear_clock.FRONT_PROBE_MAX_S, ear_driver.FRONT_PROBE_MAX_S)
        self.assertIs(ear_clock.STATE_RUNNING_FOREGROUND, ear_driver.STATE_RUNNING_FOREGROUND)


class WindowTests(unittest.TestCase):
    def test_a_window_runs_from_just_before_the_push_returned_to_the_next_push(self) -> None:
        steps = make_steps()
        windows = ear_clock.causal_windows(steps, end_ns=at(12.0))
        launch = next(w for w in windows if w.step == "launch")
        self.assertEqual((launch.start_ns, launch.end_ns), (at(2.5 - 0.1), at(6.0)))
        last = windows[-1]
        self.assertEqual((last.step, last.end_ns), ("recorder-stop", at(12.0)))

    def test_the_last_step_needs_the_end_of_the_capture(self) -> None:
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.causal_windows(make_steps())

    def test_a_record_without_times_is_refused(self) -> None:
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.causal_windows([{"step": "x"}], end_ns=1)

    def test_failed_step_stop_manual_and_mismatched_run_id_are_refused(self) -> None:
        steps = make_steps()
        bad_step = list(steps)
        bad_step[1] = dict(bad_step[1], ok=False)
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(bad_step, capture(), "launch", "tap")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(make_steps(front_verified=False), capture(), "launch", "tap")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(
                steps, capture(ok=False, reason="stop", incomplete=False), "launch", "tap"
            )
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(
                steps, capture(ok=True, reason="stop", incomplete=True), "launch", "tap"
            )
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(steps, capture(run_id="other-run"), "launch", "tap")
        end_only_manual = capture()
        end_only_manual[-1]["manual"] = True
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(steps, end_only_manual, "launch", "tap")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(steps, capture(manual=True), "launch", "tap")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(steps, capture(run_id="ctl-1"), "launch", "tap")
        # R6: failed or missing recorder-stop MUST refuse slicing!
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(make_steps(stop_ok=False), capture(), "launch", "tap")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(make_steps(include_stop=False), capture(), "launch", "tap")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(make_steps(stop_run_id="wrong"), capture(), "launch", "tap")

    def test_a_run_of_steps_spans_its_first_window_to_its_last(self) -> None:
        steps = make_steps()
        window = ear_clock.window_for(steps, capture(), "launch", "tap")
        self.assertEqual((window.start_ns, window.end_ns), (at(2.4), at(9.0)))
        self.assertEqual(window.step, "launch..tap")
        self.assertEqual((window.first_step, window.last_step), ("launch", "tap"))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(steps, capture(), "tap", "launch")
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.window_for(steps, capture(), "nope")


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
        windows = {w.step: w for w in ear_clock.causal_windows(make_steps(), at(12.0))}
        launch = ear_clock.slice_clip(self.audio, self.clock, windows["launch"])
        self.assertEqual(len(ear_audio.speech_bursts(launch)), 1)
        self.assertEqual(ear_audio.gate(launch).status, "OK")
        tap = ear_clock.slice_clip(self.audio, self.clock, windows["tap"])
        self.assertEqual(ear_audio.gate(tap).status, "OK")

    def test_sample_rate_mismatch_and_truncated_audio_are_refused(self) -> None:
        wrong_rate = ear_clock.ClockMap(T0, 48000, "run-1")
        window = ear_clock.Window("launch", "launch", "launch", at(2.4), at(6.0))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.slice_clip(self.audio, wrong_rate, window)
        too_long = ear_clock.Window("big", "big", "big", at(0.0), at(14.0))
        with self.assertRaises(ear_clock.ClockError):
            ear_clock.slice_clip(self.audio, self.clock, too_long)


class CommandLineTests(unittest.TestCase):
    def _write_run(
        self,
        root: Path,
        audio: ear_audio.Audio,
        *,
        digest_override: str | None = None,
        stop_ok: bool = True,
    ) -> tuple[Path, Path, Path, str]:
        audio_path = root / "audio.wav"
        ear_audio.write_wav(audio_path, audio)
        real_sha = ear_audio.sha256_file(audio_path)
        recorded_sha = digest_override if digest_override is not None else real_sha
        cap_path = root / "capture.jsonl"
        events_path = root / "events.jsonl"
        cap_path.write_text(
            "\n".join(json.dumps(r) for r in capture(audio_sha256=recorded_sha)) + "\n"
        )
        events_path.write_text(
            "\n".join(json.dumps(r) for r in make_steps(stop_ok=stop_ok, stop_digest=recorded_sha))
            + "\n"
        )
        return cap_path, events_path, audio_path, real_sha

    def test_slice_requires_matching_recorder_digest_and_writes_mandatory_meta_0600(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            audio = ear_audio.concat(
                [
                    tone_between(3.0, 4.0, 5.0),
                    ear_audio.silence(2.0, RATE),
                    tone_between(0.0, 1.0, 5.0),
                ]
            )
            cap_path, events_path, audio_path, real_sha = self._write_run(root, audio)
            out_clip = root / "clip.wav"
            meta_path = root / "clip.slice.json"
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = ear_clock.main(
                    [
                        "slice",
                        "--capture",
                        str(cap_path),
                        "--events",
                        str(events_path),
                        "--audio",
                        str(audio_path),
                        "--step",
                        "launch",
                        "--out",
                        str(out_clip),
                        "--meta-out",
                        str(meta_path),
                    ]
                )
            self.assertEqual(code, 0)
            self.assertEqual(out_clip.stat().st_mode & 0o777, 0o600)
            self.assertEqual(meta_path.stat().st_mode & 0o777, 0o600)
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
            self.assertEqual(meta["kind"], "ear-slice")
            self.assertEqual(meta["run_id"], "run-1")
            self.assertEqual(meta["step"], "launch")
            self.assertEqual(meta["window"], "launch")
            self.assertEqual(meta["source_audio_sha256"], real_sha)
            self.assertEqual(meta["clip_sha256"], ear_audio.sha256_file(out_clip))
            self.assertFalse(meta["manual"])

            # R6: same-rate WAV from another run (digest mismatch) MUST be refused and invalidate outputs!
            other_audio = root / "other.wav"
            ear_audio.write_wav(other_audio, tone_between(0.0, 1.0, 12.0))
            with contextlib.redirect_stderr(io.StringIO()):
                bad_digest_rc = ear_clock.main(
                    [
                        "slice",
                        "--capture",
                        str(cap_path),
                        "--events",
                        str(events_path),
                        "--audio",
                        str(other_audio),
                        "--step",
                        "launch",
                        "--out",
                        str(out_clip),
                        "--meta-out",
                        str(meta_path),
                    ]
                )
            self.assertEqual(bad_digest_rc, 2)
            self.assertFalse(out_clip.exists())
            self.assertFalse(meta_path.exists())

    def test_slice_refuses_failed_recorder_stop_and_missing_meta_out(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            audio = tone_between(0.0, 1.0, 12.0)
            cap_path, events_path, audio_path, _ = self._write_run(root, audio, stop_ok=False)
            out_clip = root / "clip.wav"
            meta_path = root / "clip.slice.json"
            with contextlib.redirect_stderr(io.StringIO()):
                rc = ear_clock.main(
                    [
                        "slice",
                        "--capture",
                        str(cap_path),
                        "--events",
                        str(events_path),
                        "--audio",
                        str(audio_path),
                        "--step",
                        "launch",
                        "--out",
                        str(out_clip),
                        "--meta-out",
                        str(meta_path),
                    ]
                )
            self.assertEqual(rc, 2)
            self.assertFalse(out_clip.exists())
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
                ear_clock.parse_arguments(
                    [
                        "slice",
                        "--capture",
                        str(cap_path),
                        "--events",
                        str(events_path),
                        "--audio",
                        str(audio_path),
                        "--step",
                        "launch",
                        "--out",
                        str(out_clip),
                    ]
                )
            self.assertEqual(caught.exception.code, 2)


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
