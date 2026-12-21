#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tie the driver's step times to the recorder's media time, and cut a clip by step.

The driver (`ear_driver.py`) and the recorder write two JSON-lines logs on the
one Mac monotonic clock (`time.monotonic_ns()`, the clock behind
`CLOCK_UPTIME_RAW` and `mach_absolute_time`):

- `events.jsonl`, one record per step: `step`, `check`, `op`, `argv`,
  `t_push_start_mono_ns` (just before the command is sent),
  `t_push_done_mono_ns` (the command returned), `t_reply_mono_ns` (its reply was
  read), `front` (the bundle in front once the step is done, or null when the
  step does not change it) and `ok`.
- `capture.jsonl`, written by the recorder: `start` (with
  `audio_first_pts_ns`, the clock time of the first audio sample, and
  `sample_rate`), `gate` (`open`, with the clock time of the decision), `mark`,
  `frames` (counts kept and dropped), and `end`.

A sound a step causes cannot come before the step's command was pushed and
ends at the next push, so the clip of step *i* is
`[t_push_done_i - lead, t_push_start_{i+1}]` (the last step runs to the end of
the capture). `verify-gate` checks after a run that the recorder kept video
only while one of the allowed applications was in front.

    ear_clock.py slice --capture capture.jsonl --events events.jsonl \\
        --audio audio.wav --step ID [--through ID] --out clip.wav
    ear_clock.py verify-gate --capture capture.jsonl --events events.jsonl --allow BUNDLE...
"""

from __future__ import annotations

import argparse
import json
import sys
from dataclasses import dataclass
from pathlib import Path

import ear_audio

NS = 1_000_000_000
# A sound can start a little before the command's own return: the device acts
# while the command is still reporting.
DEFAULT_LEAD_S = 0.1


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

    @classmethod
    def from_capture(cls, records: list[dict]) -> ClockMap:
        start = next((r for r in records if r.get("kind") == "start"), None)
        if start is None:
            raise ClockError("the capture log has no start record")
        try:
            return cls(int(start["audio_first_pts_ns"]), int(start["sample_rate"]))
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


def window_for(
    steps: list[dict], capture: list[dict], first: str, through: str | None = None
) -> Window:
    windows = causal_windows(steps, capture_end_ns(capture))
    names = [w.step for w in windows]
    last = through or first
    for wanted in (first, last):
        if wanted not in names:
            raise ClockError(f"no step {wanted!r}; the log has {names}")
    a, b = names.index(first), names.index(last)
    if b < a:
        raise ClockError(f"step {last!r} comes before {first!r}")
    return Window(f"{first}..{last}" if b > a else first, windows[a].start_ns, windows[b].end_ns)


def slice_clip(audio: ear_audio.Audio, clock: ClockMap, window: Window) -> ear_audio.Audio:
    """The part of the capture a window covers, clipped to the file."""
    start = max(0.0, clock.media_seconds(window.start_ns))
    end = min(len(audio.samples) / audio.rate, clock.media_seconds(window.end_ns))
    if end <= start:
        raise ClockError(f"window {window.step} lies outside the recorded sound")
    return ear_audio.slice_audio(audio, start, end)


def gate_intervals(capture: list[dict]) -> list[tuple[int, int]]:
    """The time spans the recorder kept video, from its `gate` records."""
    spans = []
    opened: int | None = None
    for record in capture:
        kind = record.get("kind")
        if kind == "gate":
            if record.get("open") and opened is None:
                opened = int(record["host_ns"])
            elif not record.get("open") and opened is not None:
                spans.append((opened, int(record["host_ns"])))
                opened = None
        elif kind == "end" and opened is not None:
            spans.append((opened, int(record["host_ns"])))
            opened = None
    if opened is not None:
        raise ClockError("the gate was open and the capture has no end record")
    return spans


def front_intervals(steps: list[dict], end_ns: int) -> list[tuple[str, int, int]]:
    """When each application was surely in front, from the step log.

    An application is in front from the reply of the step that brought it there
    to the push of the next step that changes the front: the span is the
    conservative one, so a gate that lies inside it is safe.
    """
    spans: list[tuple[str, int, int]] = []
    current: tuple[str, int] | None = None
    for record in steps:
        if record.get("front") is None:
            continue
        if current is not None:
            spans.append((current[0], current[1], int(record["t_push_start_mono_ns"])))
        reply = record.get("t_reply_mono_ns", record["t_push_done_mono_ns"])
        current = (str(record["front"]), int(reply))
    if current is not None:
        spans.append((current[0], current[1], end_ns))
    return spans


def verify_gate(capture: list[dict], steps: list[dict], allowed: set[str]) -> list[str]:
    """Problems with the recorder's video gate; an empty list means it kept the rule."""
    end = capture_end_ns(capture)
    if end is None:
        return ["the capture has no end record"]
    problems = []
    safe = [(s, e) for bundle, s, e in front_intervals(steps, end) if bundle in allowed]
    for opened, closed in gate_intervals(capture):
        if not any(s <= opened and closed <= e for s, e in safe):
            problems.append(
                f"video was kept from {opened} to {closed}, not wholly inside one span "
                f"with an allowed application in front"
            )
    return problems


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
    check = sub.add_parser("verify-gate", help="check that video was kept only while allowed")
    check.add_argument("--capture", required=True, type=Path)
    check.add_argument("--events", required=True, type=Path)
    check.add_argument("--allow", required=True, nargs="+", metavar="BUNDLE")
    return parser.parse_args(argv)


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    try:
        capture = read_jsonl(options.capture)
        steps = read_jsonl(options.events)
        if options.command == "slice":
            window = window_for(steps, capture, options.step, options.through)
            audio = ear_audio.read_wav(options.audio)
            clip = slice_clip(audio, ClockMap.from_capture(capture), window)
            ear_audio.write_wav(options.out, clip)
            print(json.dumps({"window": window.step, "seconds": len(clip.samples) / clip.rate}))
            return 0
        problems = verify_gate(capture, steps, set(options.allow))
    except (ClockError, ear_audio.AudioError, OSError) as error:
        print(f"ear_clock: {error}", file=sys.stderr)
        return 2
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
