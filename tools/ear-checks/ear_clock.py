#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tie the driver's step times to the recorder's media time, and cut a clip by step.

The driver (`ear_driver.py`) and the recorder write two JSON-lines logs on the
one Mac monotonic clock (`time.monotonic_ns()`, the clock behind
`CLOCK_UPTIME_RAW` and `mach_absolute_time`):

- `events.jsonl`, one record per step: `step`, `kind`, `op`, `argv`,
  `t_push_start_mono_ns`, `t_push_done_mono_ns`, `t_reply_mono_ns`, `front`
  (planned only, never trusted for video), `front_probes` (actual device
  `state --host` readings), `run_id`, and `ok`.
- `capture.jsonl`, written by the recorder: `start` (with
  `audio_first_pts_ns`, `sample_rate`, `run_id`), `gate` (`open`,
  `kept_segment`), `mark`, `frames`, and `end` (`reason`, `incomplete`).

A sound a step causes cannot come before the step's command was pushed and
ends at the next push, so the clip of step *i* is
`[t_push_done_i - lead, t_push_start_{i+1}]` (the last step runs to the end of
the capture). `slice` requires matching sample rate, full duration coverage,
successful steps, and a completed capture, and invalidates any prior output
on failure. `verify-gate` checks after a run that video was kept only inside
spans proven by device foreground readings at both ends.

    ear_clock.py slice --capture capture.jsonl --events events.jsonl \\
        --audio audio.wav --step ID [--through ID] --out clip.wav
    ear_clock.py verify-gate --capture capture.jsonl --events events.jsonl --allow BUNDLE...
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from dataclasses import dataclass
from pathlib import Path

import ear_audio

NS = 1_000_000_000
# A sound can start a little before the command's own return: the device acts
# while the command is still reporting.
DEFAULT_LEAD_S = 0.1
DURATION_TOLERANCE_S = 0.05
STATE_RUNNING_FOREGROUND = 4
DEFAULT_MAX_PROBE_GAP_S = 15.0
DEFAULT_MAX_PROBE_LATENCY_S = 5.0


class ClockError(ValueError):
    """A log is missing something the alignment needs."""


@dataclass(frozen=True)
class Window:
    step: str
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
    run_id: str | None = None

    @classmethod
    def from_capture(cls, records: list[dict]) -> ClockMap:
        start = next((r for r in records if r.get("kind") == "start"), None)
        if start is None:
            raise ClockError("the capture log has no start record")
        try:
            return cls(
                int(start["audio_first_pts_ns"]),
                int(start["sample_rate"]),
                start.get("run_id"),
            )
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
        windows.append(Window(str(record["step"]), begin, max(begin, finish)))
    return windows


def capture_end_ns(records: list[dict]) -> int | None:
    end = next((r for r in reversed(records) if r.get("kind") == "end"), None)
    return int(end["host_ns"]) if end else None


def capture_end_record(records: list[dict]) -> dict | None:
    return next((r for r in reversed(records) if r.get("kind") == "end"), None)


def window_for(
    steps: list[dict], capture: list[dict], first: str, through: str | None = None
) -> Window:
    end = capture_end_record(capture)
    if end is None:
        raise ClockError("the capture has no end record")
    if end.get("incomplete") is True or (
        "reason" in end and end.get("reason") not in (None, "stop")
    ):
        raise ClockError(f"the capture did not finish cleanly: {end.get('reason')!r}")
    start_rec = next((r for r in capture if r.get("kind") == "start"), None)
    cap_run_id = start_rec.get("run_id") if start_rec else None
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
        step_run_id = record.get("run_id")
        if cap_run_id and step_run_id and step_run_id != cap_run_id:
            raise ClockError(
                f"step {record.get('step')!r} belongs to run {step_run_id!r}, not {cap_run_id!r}"
            )
    return Window(f"{first}..{last}" if b > a else first, windows[a].start_ns, windows[b].end_ns)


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


def gate_intervals(capture: list[dict], *, include_dropped: bool = False) -> list[tuple[int, int]]:
    """The time spans the recorder kept video, from its `gate` records.

    Segments explicitly marked `kept_segment: false` were discarded and deleted
    by the recorder and are omitted unless `include_dropped` is true.
    """
    spans = []
    opened: int | None = None
    for record in capture:
        kind = record.get("kind")
        if kind == "gate":
            if record.get("open") and opened is None:
                opened = int(record["host_ns"])
            elif not record.get("open") and opened is not None:
                if include_dropped or record.get("kept_segment") is not False:
                    spans.append((opened, int(record["host_ns"])))
                opened = None
        elif kind == "end" and opened is not None:
            spans.append((opened, int(record["host_ns"])))
            opened = None
    if opened is not None:
        raise ClockError("the gate was open and the capture has no end record")
    return spans


def proven_front_intervals(
    steps: list[dict],
    allowed: set[str],
    *,
    max_gap_s: float = DEFAULT_MAX_PROBE_GAP_S,
    max_latency_s: float = DEFAULT_MAX_PROBE_LATENCY_S,
) -> list[tuple[str, int, int]]:
    """Intervals proven by device `state --host` readings (state == 4) at BOTH ends.

    Planned `front` fields are NEVER trusted. Two consecutive timely,
    successful foreground probes for the same allowed bundle establish the
    proven span `[probe1.t_start, probe2.t_start]`; a failed step, missing
    probe, late probe, or state != 4 breaks the chain.
    """
    max_gap_ns = round(max_gap_s * NS)
    max_lat_ns = round(max_latency_s * NS)
    spans: list[tuple[str, int, int]] = []
    prev: tuple[str, int] | None = None
    for record in steps:
        if record.get("ok") is not True:
            prev = None
            continue
        probes = record.get("front_probes")
        if not probes:
            continue
        for probe in probes:
            bundle = probe.get("bundle")
            ok = probe.get("ok") is True
            state = probe.get("state")
            t_start = probe.get("t_start_mono_ns")
            t_done = probe.get("t_done_mono_ns")
            if (
                not ok
                or state != STATE_RUNNING_FOREGROUND
                or bundle not in allowed
                or t_start is None
                or t_done is None
                or int(t_done) - int(t_start) > max_lat_ns
                or int(t_done) < int(t_start)
            ):
                prev = None
                continue
            ts = int(t_start)
            if (
                prev is not None
                and prev[0] == bundle
                and ts >= prev[1]
                and ts - prev[1] <= max_gap_ns
            ):
                spans.append((bundle, prev[1], ts))
            prev = (str(bundle), ts)
    # Merge adjacent/contiguous spans for the same bundle so a gate spanning
    # multiple heartbeats is accepted when every sub-interval is proven.
    merged: list[tuple[str, int, int]] = []
    for bundle, start, end in spans:
        if merged and merged[-1][0] == bundle and start <= merged[-1][2]:
            merged[-1] = (bundle, merged[-1][1], max(merged[-1][2], end))
        else:
            merged.append((bundle, start, end))
    return merged


def verify_gate(capture: list[dict], steps: list[dict], allowed: set[str]) -> list[str]:
    """Problems with the recorder's video gate; an empty list means every kept
    interval was proven by device readings at both ends."""
    end = capture_end_ns(capture)
    if end is None:
        return ["the capture has no end record"]
    problems = []
    safe = [(s, e) for _, s, e in proven_front_intervals(steps, allowed)]
    for opened, closed in gate_intervals(capture):
        if not any(s <= opened and closed <= e for s, e in safe):
            problems.append(
                f"video was kept from {opened} to {closed}, not wholly inside a span "
                f"proven by device foreground readings at both ends"
            )
    return problems


def _private_write_json(path: Path, data: dict) -> None:
    fd = os.open(path, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        json.dump(data, handle, ensure_ascii=False, indent=2)
        handle.write("\n")
    os.chmod(path, 0o600)


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    cut = sub.add_parser("slice", help="write the clip of a step (or a run of steps)")
    cut.add_argument("--capture", required=True, type=Path)
    cut.add_argument("--events", required=True, type=Path)
    cut.add_argument("--audio", required=True, type=Path)
    cut.add_argument("--step", required=True)
    cut.add_argument("--through", help="the last step of a run of steps")
    cut.add_argument("--out", required=True, type=Path)
    cut.add_argument("--meta-out", type=Path, help="optional JSON sidecar (mode 0600)")
    check = sub.add_parser("verify-gate", help="check that video was kept only while proven")
    check.add_argument("--capture", required=True, type=Path)
    check.add_argument("--events", required=True, type=Path)
    check.add_argument("--allow", required=True, nargs="+", metavar="BUNDLE")
    return parser.parse_args(argv)


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    if options.command == "slice":
        # Invalidate any prior output before attempting to read or slice.
        options.out.unlink(missing_ok=True)
        if options.meta_out:
            options.meta_out.unlink(missing_ok=True)
    try:
        capture = read_jsonl(options.capture)
        steps = read_jsonl(options.events)
        if options.command == "slice":
            window = window_for(steps, capture, options.step, options.through)
            clock = ClockMap.from_capture(capture)
            audio = ear_audio.read_wav(options.audio)
            clip = slice_clip(audio, clock, window)
            ear_audio.write_wav(options.out, clip)
            summary = {
                "window": window.step,
                "seconds": len(clip.samples) / clip.rate,
                "sample_rate": clip.rate,
                "run_id": clock.run_id,
                "clip_sha256": ear_audio.sha256_file(options.out),
                "source_audio_sha256": ear_audio.sha256_file(options.audio),
            }
            if options.meta_out:
                _private_write_json(options.meta_out, summary)
            print(json.dumps(summary))
            return 0
        problems = verify_gate(capture, steps, set(options.allow))
    except (ClockError, ear_audio.AudioError, OSError) as error:
        if options.command == "slice":
            options.out.unlink(missing_ok=True)
            if options.meta_out:
                options.meta_out.unlink(missing_ok=True)
        print(f"ear_clock: {error}", file=sys.stderr)
        return 2
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
