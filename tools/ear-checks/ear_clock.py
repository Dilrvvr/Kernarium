#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tie the driver's step times to the recorder's media time, and cut a verified clip by step.

The driver (`ear_driver.py`) and the sound-only recorder write two JSON-lines
logs on the one Mac monotonic clock (`time.monotonic_ns()`, the clock behind
`CLOCK_UPTIME_RAW` and `mach_absolute_time`):

- `events.jsonl`, one record per step: `step`, `kind`, `op`, `argv`,
  `t_push_start_mono_ns`, `t_push_done_mono_ns`, `t_reply_mono_ns`, `front`,
  `front_probes`, `front_verified`, `run_id`, and `ok`.
- `capture.jsonl`, written by the recorder: `start` (`audio_first_pts_ns`,
  `sample_rate`, `run_id`, optional `manual`), `mark`, `gap`, and `end`
  (`ok`, `incomplete`, `reason`, `run_id`, `audio_sha256`, `audio_seconds`,
  optional `manual`).

`slice` requires:
- a non-manual capture (`manual` is not true, `run_id` does not start with `ctl-`),
- a clean `end` record (`ok: true`, `incomplete: false`, `reason: "stop"`),
- the exact SHA-256 of `--audio` matching `end.audio_sha256`,
- a successful, matching `recorder` `stop` record in `events.jsonl` at or after
  the sliced window,
- matching `run_id`, matching sample rate, full duration coverage, successful
  steps with no `front_verified: false`, and
- a mandatory `--meta-out` slice record binding `run_id`, `step`, `window`,
  `window_start_ns`, `window_end_ns`, `source_audio_sha256`, and `clip_sha256`.

Any failure removes prior `--out` and `--meta-out` files.

    ear_clock.py slice --capture capture.jsonl --events events.jsonl \\
        --audio audio.wav --step ID [--through ID] --out clip.wav --meta-out clip.slice.json
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from dataclasses import dataclass
from pathlib import Path

import ear_audio
from ear_driver import FRONT_PROBE_MAX_S, STATE_RUNNING_FOREGROUND  # noqa: F401

NS = 1_000_000_000
DEFAULT_LEAD_S = 0.1
DURATION_TOLERANCE_S = 0.05
SHA256_HEX = re.compile(r"[0-9a-f]{64}")


class ClockError(ValueError):
    """A log or audio file fails verification for slicing."""


@dataclass(frozen=True)
class Window:
    step: str
    first_step: str
    last_step: str
    start_ns: int
    end_ns: int


def read_jsonl(path: str | Path) -> list[dict]:
    records = []
    for number, line in enumerate(Path(path).read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip():
            continue
        try:
            records.append(json.loads(line))
        except ValueError as error:
            raise ClockError(f"{path}:{number}: not JSON ({error})") from error
    return records


@dataclass(frozen=True)
class ClockMap:
    """Media time (seconds into the audio file) against the monotonic clock."""

    first_sample_ns: int
    sample_rate: int
    run_id: str

    @classmethod
    def from_capture(cls, records: list[dict]) -> ClockMap:
        start = next((r for r in records if r.get("kind") == "start"), None)
        if start is None:
            raise ClockError("the capture log has no start record")
        if start.get("manual") is True:
            raise ClockError("manual recorder_ctl.py run cannot be sliced as evidence")
        run_id = start.get("run_id")
        if not isinstance(run_id, str) or not run_id:
            raise ClockError("the start record has no run_id")
        if run_id.startswith("ctl-"):
            raise ClockError(f"manual run_id {run_id!r} cannot be sliced as evidence")
        try:
            return cls(int(start["audio_first_pts_ns"]), int(start["sample_rate"]), run_id)
        except (KeyError, TypeError, ValueError) as error:
            raise ClockError(f"the start record is incomplete: {error}") from error

    def media_seconds(self, host_ns: int) -> float:
        return (host_ns - self.first_sample_ns) / NS

    def host_ns(self, media_s: float) -> int:
        return self.first_sample_ns + round(media_s * NS)


def causal_windows(
    steps: list[dict], end_ns: int | None = None, lead_s: float = DEFAULT_LEAD_S
) -> list[Window]:
    """One window per step, in order; the steps are the records of `events.jsonl`."""
    for record in steps:
        for key in ("step", "t_push_start_mono_ns", "t_push_done_mono_ns"):
            if key not in record:
                raise ClockError(f"a step record has no {key}: {record}")
    windows = []
    lead = round(lead_s * NS)
    for index, record in enumerate(steps):
        begin = int(record["t_push_done_mono_ns"]) - lead
        if index + 1 < len(steps):
            finish = int(steps[index + 1]["t_push_start_mono_ns"])
        elif end_ns is not None:
            finish = end_ns
        else:
            raise ClockError("the last step needs the end of the capture")
        name = str(record["step"])
        windows.append(Window(name, name, name, begin, max(begin, finish)))
    return windows


def capture_end_ns(records: list[dict]) -> int | None:
    end = next((r for r in reversed(records) if r.get("kind") == "end"), None)
    return int(end["host_ns"]) if end else None


def capture_end_record(records: list[dict]) -> dict | None:
    return next((r for r in reversed(records) if r.get("kind") == "end"), None)


def verified_end_record(capture: list[dict], clock: ClockMap) -> dict:
    """Validate the recorder's completion record and return it."""
    end = capture_end_record(capture)
    if end is None:
        raise ClockError("the capture has no end record")
    if end.get("manual") is True:
        raise ClockError("manual recorder_ctl.py run cannot be sliced as evidence")
    if end.get("ok") is not True:
        raise ClockError(
            f"the capture did not finish ok: {end.get('error') or end.get('reason')!r}"
        )
    if end.get("incomplete") is not False:
        raise ClockError("the capture is marked incomplete")
    if end.get("reason") != "stop":
        raise ClockError(f"the capture did not finish cleanly: {end.get('reason')!r}")
    end_run_id = end.get("run_id")
    if end_run_id != clock.run_id:
        raise ClockError(
            f"end record run_id {end_run_id!r} does not match start run_id {clock.run_id!r}"
        )
    digest = end.get("audio_sha256")
    if not isinstance(digest, str) or not SHA256_HEX.fullmatch(digest):
        raise ClockError("the capture end record has no valid audio_sha256 digest")
    return end


def verify_source_digest(audio_path: Path, end: dict) -> str:
    """Refuse a source WAV whose exact bytes do not match the recorder's completion digest."""
    expected = end.get("audio_sha256")
    if not isinstance(expected, str) or not SHA256_HEX.fullmatch(expected):
        raise ClockError("the capture end record has no valid audio_sha256 digest")
    actual = ear_audio.sha256_file(audio_path)
    if actual != expected:
        raise ClockError(
            f"source audio digest ({actual[:12]}) does not match recorder record ({expected[:12]})"
        )
    return actual


def _verify_matching_stop(steps: list[dict], after_index: int, run_id: str, digest: str) -> None:
    """Require a successful, matching recorder-stop step at or after the sliced window."""
    stops = [
        (idx, rec)
        for idx, rec in enumerate(steps)
        if rec.get("kind") == "recorder" and rec.get("op") == "stop" and not rec.get("cleanup")
    ]
    if not stops:
        # Also refuse if only a failed stop exists anywhere.
        raise ClockError("events.jsonl has no successful non-cleanup recorder-stop step")
    matching = [
        rec
        for idx, rec in stops
        if idx >= after_index and rec.get("ok") is True and rec.get("run_id") == run_id
    ]
    if not matching:
        raise ClockError(
            f"events.jsonl has no successful matching recorder-stop for run {run_id!r} "
            "after the requested window"
        )
    stop_rec = matching[-1]
    reply_text = stop_rec.get("reply")
    if isinstance(reply_text, str) and reply_text.strip().startswith("{"):
        try:
            reply_obj = json.loads(reply_text)
        except ValueError:
            reply_obj = None
        if isinstance(reply_obj, dict):
            if reply_obj.get("ok") is not True or reply_obj.get("incomplete") is True:
                raise ClockError("recorder-stop reply indicates failure or incomplete run")
            if reply_obj.get("reason") not in (None, "stop"):
                raise ClockError(f"recorder-stop reply reason is {reply_obj.get('reason')!r}")
            if reply_obj.get("run_id") not in (None, run_id):
                raise ClockError("recorder-stop reply run_id does not match capture run_id")
            if reply_obj.get("manual") is True:
                raise ClockError("manual recorder_ctl.py run cannot be sliced as evidence")
            if (
                reply_obj.get("audio_sha256") is not None
                and reply_obj.get("audio_sha256") != digest
            ):
                raise ClockError("recorder-stop reply audio_sha256 does not match capture record")


def window_for(
    steps: list[dict], capture: list[dict], first: str, through: str | None = None
) -> Window:
    clock = ClockMap.from_capture(capture)
    end = verified_end_record(capture, clock)
    windows = causal_windows(steps, int(end["host_ns"]))
    names = [w.step for w in windows]
    last = through or first
    for wanted in (first, last):
        if wanted not in names:
            raise ClockError(f"no step {wanted!r}; the log has {names}")
    a, b = names.index(first), names.index(last)
    if b < a:
        raise ClockError(f"step {last!r} comes before {first!r}")
    for record in steps[a : b + 1]:
        if record.get("ok") is not True:
            raise ClockError(f"step {record.get('step')!r} did not succeed")
        if record.get("front_verified") is False:
            raise ClockError(
                f"step {record.get('step')!r} foreground precondition failed (not judged)"
            )
        step_run_id = record.get("run_id")
        if step_run_id != clock.run_id:
            raise ClockError(
                f"step {record.get('step')!r} belongs to run {step_run_id!r}, not {clock.run_id!r}"
            )
    _verify_matching_stop(steps, b, clock.run_id, str(end["audio_sha256"]))
    label = f"{first}..{last}" if b > a else first
    return Window(label, first, last, windows[a].start_ns, windows[b].end_ns)


def slice_clip(audio: ear_audio.Audio, clock: ClockMap, window: Window) -> ear_audio.Audio:
    """The exact part of the capture a window covers; rejects rate mismatch or short audio."""
    if audio.rate != clock.sample_rate:
        raise ClockError(
            f"audio sample rate ({audio.rate}) does not match capture log ({clock.sample_rate})"
        )
    if len(audio.samples) == 0:
        raise ClockError("recorded audio is empty")
    start = clock.media_seconds(window.start_ns)
    end = clock.media_seconds(window.end_ns)
    if end <= start:
        raise ClockError(f"window {window.step} has no duration")
    if start < -DURATION_TOLERANCE_S:
        raise ClockError(f"window {window.step} starts before the recorded sound ({start:.3f} s)")
    if end > audio.seconds + DURATION_TOLERANCE_S:
        raise ClockError(
            f"window {window.step} extends past the recorded sound "
            f"({end:.3f} s requested, {audio.seconds:.3f} s recorded)"
        )
    return ear_audio.slice_audio(audio, max(0.0, start), min(audio.seconds, end))


def _private_write_json(path: Path, data: dict) -> None:
    path.unlink(missing_ok=True)
    fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    os.fchmod(fd, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        json.dump(data, handle, ensure_ascii=False, indent=2)
        handle.write("\n")


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    cut = sub.add_parser("slice", help="write a verified clip and mandatory slice record")
    cut.add_argument("--capture", required=True, type=Path)
    cut.add_argument("--events", required=True, type=Path)
    cut.add_argument("--audio", required=True, type=Path)
    cut.add_argument("--step", required=True)
    cut.add_argument("--through", help="the last step of a run of steps")
    cut.add_argument("--out", required=True, type=Path)
    cut.add_argument(
        "--meta-out",
        required=True,
        type=Path,
        help="mandatory slice record JSON (mode 0600)",
    )
    return parser.parse_args(argv)


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    options.out.unlink(missing_ok=True)
    options.meta_out.unlink(missing_ok=True)
    try:
        capture = read_jsonl(options.capture)
        steps = read_jsonl(options.events)
        clock = ClockMap.from_capture(capture)
        end = verified_end_record(capture, clock)
        source_sha = verify_source_digest(options.audio, end)
        window = window_for(steps, capture, options.step, options.through)
        audio = ear_audio.read_wav(options.audio)
        clip = slice_clip(audio, clock, window)
        ear_audio.write_wav(options.out, clip)
        clip_sha = ear_audio.sha256_file(options.out)
        summary = {
            "kind": "ear-slice",
            "run_id": clock.run_id,
            "step": window.step,
            "first_step": window.first_step,
            "last_step": window.last_step,
            "window": window.step,
            "window_start_ns": window.start_ns,
            "window_end_ns": window.end_ns,
            "seconds": len(clip.samples) / clip.rate,
            "sample_rate": clip.rate,
            "source_audio_sha256": source_sha,
            "clip_sha256": clip_sha,
            "manual": False,
        }
        _private_write_json(options.meta_out, summary)
        print(json.dumps(summary))
        return 0
    except (ClockError, ear_audio.AudioError, OSError) as error:
        options.out.unlink(missing_ok=True)
        options.meta_out.unlink(missing_ok=True)
        print(f"ear_clock: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
