#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge added guest timer latency from paired Android boots.

A boot directory holds what run_android_timer_latency.py saved: the probe's
output (tests/integration/kernel/timer_latency_probe.cpp), the kernel trace of
the same run and boot.json.  Probe and trace use CLOCK_MONOTONIC, so for every
sample the lateness (stamp - deadline) splits into

- scheduling: the time the waiting thread was runnable but not running
  between the deadline and the stamp, read from sched_switch and
  sched_waking; and
- timer latency: the rest, from the expiry to the wake-up and from the switch
  in to the stamp.  Only this is judged.

Per boot and timer kind the statistic is the median over the probe's
repetitions of the largest of each repetition's samples.  A block is one
ABBA or BAAB group of four boots; its difference is the mean of arm B's two
boots minus the mean of arm A's two.  The 95% Student t interval of the block
differences decides the bound of BOUND_NS added latency:

    WITHIN     the interval's upper end does not exceed the bound
    EXCEEDS    the interval's lower end exceeds the bound
    UNDECIDED  otherwise

and the change: BETTER below zero, WORSE above zero, NONE around zero.

usage: timer_latency.py OUT_DIR
"""

from __future__ import annotations

import dataclasses
import gzip
import json
import math
import pathlib
import re
import statistics
import sys

# Standalone tools must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True

KINDS = (
    "timerfd-once",
    "timerfd-periodic",
    "nanosleep",
    "setitimer-once",
    "setitimer-periodic",
)
SAMPLES = 96
BOUND_NS = 1_000_000
# The trace is stamped in microseconds, the probe in nanoseconds.
CLOCK_TOLERANCE_NS = 3_000
# An interval timer's deadline that is known less well than this leaves its
# sample out, and a boot with a larger share of them out cannot be judged.
UNCERTAINTY_LIMIT_NS = 100_000
LEFT_OUT_SHARE = 0.01
STATISTICS = ("max", "p99", "p95", "p50")
# Two-sided 95% Student t quantiles by degrees of freedom.
T95 = {
    1: 12.706,
    2: 4.303,
    3: 3.182,
    4: 2.776,
    5: 2.571,
    6: 2.447,
    7: 2.365,
    8: 2.306,
    9: 2.262,
    10: 2.228,
    11: 2.201,
    12: 2.179,
    13: 2.160,
    14: 2.145,
    15: 2.131,
    16: 2.120,
    17: 2.110,
    18: 2.101,
    19: 2.093,
    20: 2.086,
    25: 2.060,
    30: 2.042,
    60: 2.000,
}
ORDERS = {1: "ABBA", 0: "BAAB"}


class Invalid(Exception):
    """The evidence cannot be judged."""


@dataclasses.dataclass(frozen=True)
class Sample:
    rep: int
    kind: int
    index: int
    deadline: int
    stamp: int
    count: int
    uncertainty: int


@dataclasses.dataclass(frozen=True)
class Split:
    lateness: int
    scheduling: int
    latency: int
    delivery: int | None


@dataclasses.dataclass(frozen=True)
class Boot:
    arm: str
    block: int
    position: int
    engine: str
    cpus: int
    # kind -> statistic -> ns, of the timer latency
    latency: dict
    # kind -> statistic -> ns, of the scheduling delay
    scheduling: dict
    # kind -> statistic -> ns, of the whole lateness
    lateness: dict


def parse_probe(text: str) -> tuple[int, int, list[Sample]]:
    """The probe's thread id, CPU count and samples."""
    header = re.search(r"^P (\d+) (\d+)\s*$", text, re.M)
    if not header:
        raise Invalid("the probe printed no header")
    samples = [
        Sample(*map(int, fields.split()))
        for fields in re.findall(r"^S ((?:-?\d+ ){6}-?\d+)\s*$", text, re.M)
    ]
    reps = sorted({sample.rep for sample in samples})
    for rep in reps:
        for kind in range(len(KINDS)):
            found = [s.index for s in samples if s.rep == rep and s.kind == kind]
            if found != list(range(SAMPLES)):
                raise Invalid(
                    f"rep {rep} {KINDS[kind]}: {len(found)} samples, not {SAMPLES} in order"
                )
    if not reps:
        raise Invalid("the probe printed no samples")
    return int(header[1]), int(header[2]), samples


TRACE_LINE = re.compile(
    r"^\s*.+-(\d+)\s+\[(\d+)\]\s+\S+\s+(\d+)\.(\d{6}): (sched_switch|sched_waking): (.*)$"
)


def parse_trace(lines, tid: int) -> list[tuple[int, str]]:
    """The thread's changes of state, as (nanoseconds, state), in time order.

    "running" is a switch in, "runnable" a switch out that leaves the thread
    wanting the CPU, "sleeping" any other switch out, and "waking" the wake-up
    of a sleeping thread, from when it wants the CPU again."""
    transitions = []
    for line in lines:
        match = TRACE_LINE.match(line)
        if not match:
            continue
        time = int(match[3]) * 1_000_000_000 + int(match[4]) * 1_000
        event, arguments = match[5], match[6]
        if event == "sched_waking":
            found = re.search(r"\bpid=(\d+) ", arguments)
            if found and int(found[1]) == tid:
                transitions.append((time, "waking"))
            continue
        switch = re.search(
            r"\bprev_pid=(\d+) prev_prio=\d+ prev_state=(\S+) ==> .*\bnext_pid=(\d+) ", arguments
        )
        if not switch:
            raise Invalid(f"an unreadable sched_switch line: {line.strip()[:200]}")
        if int(switch[1]) == tid:
            transitions.append((time, "runnable" if switch[2].startswith("R") else "sleeping"))
        if int(switch[3]) == tid:
            transitions.append((time, "running"))
    transitions.sort(key=lambda entry: entry[0])
    states, state = [], "running"
    for time, what in transitions:
        # A wake-up of a thread that has not left its CPU changes nothing.
        if what == "waking" and state != "sleeping":
            continue
        state = "runnable" if what == "waking" else what
        states.append((time, what))
    return states


def split_samples(samples: list[Sample], states: list[tuple[int, str]]) -> list[Split]:
    """Each sample's lateness, scheduling delay, timer latency and delivery."""
    runnable, wakings, begun = [], [], None
    for time, what in states:
        if what in ("runnable", "waking"):
            if what == "waking":
                wakings.append(time)
            begun = time if begun is None else begun
        elif what == "running":
            if begun is not None:
                runnable.append((begun, time))
                begun = None
        else:
            begun = None
    if not runnable and not wakings:
        raise Invalid("the trace holds nothing of the probe's thread")
    result = []
    waking_at, interval_at = 0, 0
    for sample in samples:
        start, end = sample.deadline, sample.stamp
        slack = CLOCK_TOLERANCE_NS + max(sample.uncertainty, 0)
        if sample.uncertainty <= UNCERTAINTY_LIMIT_NS and end < start - slack:
            raise Invalid(f"a stamp {start - end} ns before its deadline")
        while waking_at < len(wakings) and wakings[waking_at] < start - CLOCK_TOLERANCE_NS:
            waking_at += 1
        delivery = None
        if waking_at < len(wakings) and wakings[waking_at] <= end + CLOCK_TOLERANCE_NS:
            delivery = wakings[waking_at] - start
        while interval_at < len(runnable) and runnable[interval_at][1] <= start:
            interval_at += 1
        scheduling = 0
        scan = interval_at
        while scan < len(runnable) and runnable[scan][0] < end:
            low, high = runnable[scan]
            scheduling += max(0, min(high, end) - max(low, start))
            scan += 1
        lateness = end - start
        latency = lateness - scheduling
        if sample.uncertainty <= UNCERTAINTY_LIMIT_NS and latency < -slack:
            raise Invalid(f"a latency of {latency} ns: the clocks of probe and trace differ")
        result.append(Split(lateness, scheduling, latency, delivery))
    return result


def quantile(values: list[int], share: float) -> float:
    ordered = sorted(values)
    position = share * (len(ordered) - 1)
    low = int(position)
    return ordered[low] + (position - low) * (
        ordered[min(low + 1, len(ordered) - 1)] - ordered[low]
    )


def boot_statistics(samples: list[Sample], values: list[int], kind: int) -> dict:
    """The statistics of one kind's values: the max is the median of the reps' maxima."""
    chosen = [value for sample, value in zip(samples, values, strict=True) if sample.kind == kind]
    per_rep = {}
    for sample, value in zip(samples, values, strict=True):
        if sample.kind == kind:
            per_rep[sample.rep] = max(value, per_rep.get(sample.rep, value))
    return {
        "max": statistics.median(per_rep.values()),
        "p99": quantile(chosen, 0.99),
        "p95": quantile(chosen, 0.95),
        "p50": quantile(chosen, 0.50),
    }


def read_text(path: pathlib.Path) -> str:
    if path.suffix == ".gz":
        with gzip.open(path, "rt", errors="replace") as stream:
            return stream.read()
    return path.read_text(errors="replace")


def judge_boot(probe: str, trace: str, meta: dict) -> Boot:
    """One boot's statistics from the probe's output and the trace."""
    tid, cpus, samples = parse_probe(probe)
    if cpus != meta["cpus"]:
        raise Invalid(f"the probe ran on {cpus} CPUs, not {meta['cpus']}")
    splits = split_samples(samples, parse_trace(trace.splitlines(), tid))
    kept = [i for i, s in enumerate(samples) if s.uncertainty <= UNCERTAINTY_LIMIT_NS]
    if len(samples) - len(kept) > LEFT_OUT_SHARE * len(samples):
        raise Invalid(f"{len(samples) - len(kept)} of {len(samples)} deadlines are uncertain")
    samples, splits = [samples[i] for i in kept], [splits[i] for i in kept]
    tables = {
        name: {
            kind: boot_statistics(samples, [getattr(split, name) for split in splits], kind)
            for kind in range(len(KINDS))
        }
        for name in ("latency", "scheduling", "lateness")
    }
    return Boot(
        arm=meta["arm"],
        block=meta["block"],
        position=meta["position"],
        engine=meta["engine"],
        cpus=meta["cpus"],
        **tables,
    )


def load_boot(directory: pathlib.Path) -> Boot:
    meta = json.loads((directory / "boot.json").read_text())
    trace = directory / "trace.txt.gz"
    return judge_boot((directory / "probe.txt").read_text(), read_text(trace), meta)


def t95(degrees: int) -> float:
    return T95[max(df for df in T95 if df <= degrees)]


def interval(differences: list[float]) -> tuple[float, float, float]:
    """The mean of the differences and the ends of its 95% interval."""
    if len(differences) < 2:
        raise Invalid("an interval needs at least two blocks")
    mean = statistics.mean(differences)
    half = t95(len(differences) - 1) * statistics.stdev(differences) / math.sqrt(len(differences))
    return mean, mean - half, mean + half


def bound_verdict(low: float, high: float, bound: float = BOUND_NS) -> str:
    if high <= bound:
        return "WITHIN"
    return "EXCEEDS" if low > bound else "UNDECIDED"


def change_verdict(low: float, high: float) -> str:
    if high < 0:
        return "BETTER"
    return "WORSE" if low > 0 else "NONE"


def block_differences(boots: list[Boot], value) -> list[float]:
    """Arm B minus arm A of each complete block, in block order."""
    result = []
    for block in sorted({boot.block for boot in boots}):
        rows = sorted((b for b in boots if b.block == block), key=lambda b: b.position)
        expected = ORDERS[block % 2]
        order = "".join(b.arm for b in rows)
        if len(rows) < 4:
            continue
        if order != expected:
            raise Invalid(f"block {block} ran {order}, not {expected}")
        result.append(
            statistics.mean(value(b) for b in rows if b.arm == "B")
            - statistics.mean(value(b) for b in rows if b.arm == "A")
        )
    return result


def mean_difference(boots: list[Boot], table: str, kind: int, statistic: str) -> list[float]:
    """The block differences of one table's kind and statistic."""
    return block_differences(boots, lambda boot: getattr(boot, table)[kind][statistic])


def judge_row(boots: list[Boot], kind: int, statistic: str) -> dict | None:
    """The row of one kind and statistic, or None with fewer than two blocks."""
    differences = mean_difference(boots, "latency", kind, statistic)
    if len(differences) < 2:
        return None
    mean, low, high = interval(differences)
    scheduling = statistics.mean(mean_difference(boots, "scheduling", kind, statistic))
    lateness = statistics.mean(mean_difference(boots, "lateness", kind, statistic))
    return {
        "engine": boots[0].engine,
        "cpus": boots[0].cpus,
        "kind": KINDS[kind],
        "statistic": statistic,
        "blocks": len(differences),
        "mean_ms": mean / 1e6,
        "low_ms": low / 1e6,
        "high_ms": high / 1e6,
        "scheduling_mean_ms": scheduling / 1e6,
        "lateness_mean_ms": lateness / 1e6,
        "bound": bound_verdict(low, high),
        "change": change_verdict(low, high),
    }


def judge(boots: list[Boot]) -> list[dict]:
    """One row for each engine, vCPU count, timer kind and statistic."""
    rows = []
    for engine, cpus in sorted({(b.engine, b.cpus) for b in boots}):
        chosen = [b for b in boots if b.engine == engine and b.cpus == cpus]
        for kind in range(len(KINDS)):
            for statistic in STATISTICS:
                row = judge_row(chosen, kind, statistic)
                if row:
                    rows.append(row)
    return rows


def blocks_needed(differences: list[float], margin: float = BOUND_NS) -> int:
    """The fewest blocks whose interval half-width, at this spread, is below the margin."""
    spread = statistics.stdev(differences)
    for blocks in range(2, 1000):
        if t95(blocks - 1) * spread / math.sqrt(blocks) <= margin:
            return blocks
    return 1000


def main(arguments: list[str]) -> int:
    if len(arguments) != 1:
        print("usage: timer_latency.py OUT_DIR", file=sys.stderr)
        return 2
    directories = sorted(
        p.parent
        for p in pathlib.Path(arguments[0]).glob("*/boot.json")
        if not p.parent.name.endswith(".partial")
    )
    boots = [load_boot(directory) for directory in directories]
    if not boots:
        print("no boots", file=sys.stderr)
        return 2
    rows = judge(boots)
    if not rows:
        print("fewer than two complete blocks", file=sys.stderr)
        return 2
    print("\t".join(rows[0]))
    for row in rows:
        print("\t".join(f"{v:.3f}" if isinstance(v, float) else str(v) for v in row.values()))
    return 1 if any(r["statistic"] == "max" and r["bound"] == "EXCEEDS" for r in rows) else 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
