#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge added guest timer latency from paired Android boots.

A boot directory holds what run_android_timer_latency.py saved: the probe's
output (tests/integration/kernel/timer_latency_probe.cpp), the kernel trace of
the same run, the run's report and boot.json.  Probe and trace use
CLOCK_MONOTONIC.  For every sample the trace gives

- the programmed deadline: the softexpires of the hrtimer_start that armed the
  timer for the probe (the time it asked for; for ITIMER_REAL, which the probe
  cannot read exactly, the kernel's own);
- the expiry: the time of the hrtimer_expire_entry of that arm; and
- the return: the probe's stamp once its wait has returned.

Only the expiry latency (expiry - deadline) is judged.  Reported beside it are
the lateness (return - deadline), of which the scheduling delay is the time the
waiting thread was runnable but not running (sched_switch and sched_waking),
the return latency is the rest, and the delivery is the time from the deadline
to the thread's wake-up.

Per boot and timer kind the statistic is the median over the probe's
repetitions of the largest of each repetition's samples.  A block is one
ABBA or BAAB group of four boots; its difference is the mean of arm B's two
boots minus the mean of arm A's two.  The 95% Student t interval of the block
differences decides the bound of BOUND_NS added latency:

    WITHIN     the interval's upper end does not exceed the bound
    EXCEEDS    the interval's lower end exceeds the bound
    UNDECIDED  otherwise

and the change: BETTER below zero, WORSE above zero, NONE around zero.

A sample whose expiry the trace does not hold is left out and reported.  A
verdict stands only if it holds whatever the left-out values were, from none
late at all to MISSING_HIGH_NS.

A boot is judged only when its run completed: the probe's every repetition and
its end line, a trace that covers the run from the start marker to the end one,
no lost event on any CPU, and as many arms of ITIMER_REAL as the probe's
signals need.

A directory holds one comparison, planned before its first boot in
manifest.json: the arms, the cells (engine and vCPU count), the blocks of each
cell, the required statistics and every other input.  Every boot must match the
plan, or the directory is refused.  The required rows are every timer kind in
every planned cell, of each required statistic.  The verdict and the exit
status are

    PASS          0  every planned block ran and every required row is WITHIN
    FAIL          1  a required row EXCEEDS, or a guest showed a fault
    (refused)     2  the directory is not the comparison its manifest plans
    INCONCLUSIVE  3  anything else

--exploratory judges the complete blocks of an unfinished comparison.  Its rows
are labelled and it never passes.

usage: timer_latency.py [--exploratory] OUT_DIR
"""

from __future__ import annotations

import dataclasses
import gzip
import itertools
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
# A window the probe read an interval timer's deadline in that is wider than
# this says nothing about it.
UNCERTAINTY_LIMIT_NS = 100_000
# The kernel function of each kind's timer, as the trace names it.
FUNCTIONS = ("timerfd_tmrproc", "timerfd_tmrproc", "hrtimer_wakeup", "it_real_fn", "it_real_fn")
# The arms of ITIMER_REAL in one repetition: one for each one-shot sample, and
# for the periodic ones the first and one after every signal.
INTERVAL_ARMS = 2 * SAMPLES + 1
# The most a left-out sample can have been late: the probe gives a timer no
# longer before it stops.
MISSING_HIGH_NS = 2_000_000_000
# Beyond this many blocks with a left-out value a verdict is not worked out.
MAX_OPEN_BLOCKS = 12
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

MANIFEST = "manifest.json"
ATTEMPTS = "attempts.jsonl"
MANIFEST_FORMAT = 2
REQUIRED = ("max", "p50")
PASS, FAIL, REFUSED, INCONCLUSIVE = 0, 1, 2, 3
VERDICTS = {PASS: "PASS", FAIL: "FAIL", INCONCLUSIVE: "INCONCLUSIVE"}
# The fields a boot must share with the plan, apart from its arm's launcher.
BOOT_FIELDS = ("probe_sha256", "release", "memory", "reps", "spinner")


class Invalid(Exception):
    """The evidence cannot be judged."""


class Early(Invalid):
    """A timer fired before its deadline: a fault of the guest, not of the evidence."""


class Refused(Exception):
    """The directory does not hold the comparison its manifest plans."""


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
    # kind -> statistic -> ns, of the expiry latency, which is judged
    expiry: dict
    # kind -> statistic -> ns, of the return latency
    latency: dict
    # kind -> statistic -> ns, of the scheduling delay
    scheduling: dict
    # kind -> statistic -> ns, of the whole lateness
    lateness: dict
    # kind -> statistic -> ns, from the deadline to the wake-up
    delivery: dict
    # kind -> ns, the largest lateness of any sample
    peak: dict
    # kind -> statistic -> (low, high) ns, the expiry latency's range over every
    # value a left-out sample can have had
    bounds: dict
    # (kind, rep) -> the number of left-out samples
    missing: dict
    uname: str = ""


def known(sample: Sample) -> bool:
    """Whether the sample's deadline is known.  A negative window is one that
    could not be read consistently, -1 also a timer that was not observed."""
    return 0 <= sample.uncertainty <= UNCERTAINTY_LIMIT_NS


def parse_probe(text: str, repetitions: int) -> tuple[int, int, list[Sample]]:
    """The probe's thread id, CPU count and samples of the repetitions asked."""
    header = re.search(r"^P (\d+) (\d+)\s*$", text, re.M)
    if not header:
        raise Invalid("the probe printed no header")
    trailer = re.search(r"^E (\d+) (\d+)\s*$", text, re.M)
    if not trailer:
        raise Invalid("the probe did not reach its end")
    if (int(trailer[1]), int(trailer[2])) != (repetitions, int(header[2])):
        raise Invalid("the probe's end line does not fit its run")
    samples = [
        Sample(*map(int, fields.split()))
        for fields in re.findall(r"^S ((?:-?\d+ ){6}-?\d+)\s*$", text, re.M)
    ]
    reps = sorted({sample.rep for sample in samples})
    if reps != list(range(repetitions)):
        raise Invalid(f"the probe ran repetitions {reps}, not {repetitions}")
    for rep in reps:
        for kind in range(len(KINDS)):
            found = [s.index for s in samples if s.rep == rep and s.kind == kind]
            if found != list(range(SAMPLES)):
                raise Invalid(
                    f"rep {rep} {KINDS[kind]}: {len(found)} samples, not {SAMPLES} in order"
                )
    return int(header[1]), int(header[2]), samples


TRACE_LINE = re.compile(
    r"^\s*.+-(\d+)\s+\[(\d+)\]\s+\S+\s+(\d+)\.(\d{6}): (sched_switch|sched_waking): (.*)$"
)


HRTIMER_START = re.compile(
    r"^\s*.+-(\d+)\s+\[\d+\]\s+\S+\s+\d+\.\d{6}: hrtimer_start: hrtimer=(\S+) "
    r"function=(\S+) expires=\d+ softexpires=(\d+) "
)
HRTIMER_EXPIRY = re.compile(r": hrtimer_expire_entry: hrtimer=(\S+) function=\S+ now=(\d+)\s*$")


def observe_expiries(samples: list[Sample], lines, tid: int) -> list[tuple[int, int] | None]:
    """Each sample's programmed deadline and expiry as the kernel traced them, or
    None where the trace does not hold the expiry.

    The arm of a timerfd or a sleep is the one for the absolute time the probe
    asked for.  Every signal of ITIMER_REAL comes of the next of its arms in
    turn, which the window the probe read must hold."""
    arms, armed, expired = [], {}, {}
    for line in lines:
        if start := HRTIMER_START.match(line):
            armed.pop(start[2], None)
            if int(start[1]) == tid:
                armed[start[2]] = len(arms)
                arms.append((start[3], int(start[4])))
        elif expiry := HRTIMER_EXPIRY.search(line):
            number = armed.pop(expiry[1], None)
            if number is not None:
                expired[number] = int(expiry[2])
    absolute: dict = {}
    for number, arm in enumerate(arms):
        absolute.setdefault(arm, number)
    interval = [n for n, (function, _) in enumerate(arms) if function == "it_real_fn"]
    wanted = len({sample.rep for sample in samples}) * INTERVAL_ARMS
    if len(interval) != wanted:
        raise Invalid(f"the trace holds {len(interval)} arms of ITIMER_REAL, not {wanted}")
    observed = []
    for sample in samples:
        if sample.kind < 3:
            number = absolute.get((FUNCTIONS[sample.kind], sample.deadline))
        else:
            first = sample.rep * INTERVAL_ARMS + (sample.kind - 3) * SAMPLES
            number = interval[first + sample.index]
            off = arms[number][1] - sample.deadline
            if known(sample) and abs(off) > sample.uncertainty // 2 + CLOCK_TOLERANCE_NS:
                raise Invalid(f"a window of ITIMER_REAL misses its arm by {off} ns")
        if number not in expired:
            observed.append(None)
            continue
        programmed, now = arms[number][1], expired[number]
        if now < programmed:
            raise Early(f"a timer expired {programmed - now} ns before its deadline")
        observed.append((programmed, now))
    return observed


MARKER_LINE = re.compile(r"\s(\d+)\.(\d{6}): tracing_mark_write: (tl-start|tl-end)\s*$")


def trace_markers(lines) -> tuple[int, int]:
    """When the run's start and end markers were written."""
    found = {}
    for line in lines:
        match = MARKER_LINE.search(line)
        if match:
            found[match[3]] = int(match[1]) * 1_000_000_000 + int(match[2]) * 1_000
    if set(found) != {"tl-start", "tl-end"}:
        raise Invalid("the trace lacks its start or its end marker")
    return found["tl-start"], found["tl-end"]


def check_trace_run(output: str, cpus: int) -> None:
    """The traced run's own report: every step succeeded and no CPU lost an
    event.  Every CPU of the guest must report its counters."""
    for wanted in ("probe=0", "[mono]", "cat=0", "tl-done"):
        if wanted not in output.split():
            raise Invalid(f"the traced run did not report {wanted}: {output[-800:]}")
    parts = re.split(r"^cpustats (cpu\d+)\s*$", output, flags=re.M)
    stats = dict(zip(parts[1::2], parts[2::2], strict=True))
    for cpu in sorted({f"cpu{number}" for number in range(cpus)} | set(stats)):
        for counter in ("overrun", "commit overrun", "dropped events"):
            value = re.search(rf"^{counter}: (\d+)", stats.get(cpu, ""), re.M)
            if not value:
                raise Invalid(f"the traced run did not report {counter} of {cpu}")
            if int(value[1]):
                raise Invalid(f"the trace of {cpu} lost events: {counter} {value[1]}")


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
        if known(sample) and end < start - slack:
            raise Early(f"a stamp {start - end} ns before its deadline")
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
        if known(sample) and latency < -slack:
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


def bounded_statistics(samples: list[Sample], values: list[int], kind: int) -> tuple[dict, dict]:
    """The statistics of one kind's known values, and the range of each over
    every value the left-out samples can have had."""

    def assume(missing: int) -> dict:
        assumed = [v if known(s) else missing for s, v in zip(samples, values, strict=True)]
        return boot_statistics(samples, assumed, kind)

    low, high = assume(0), assume(MISSING_HIGH_NS)
    kept = [(s, v) for s, v in zip(samples, values, strict=True) if known(s) and s.kind == kind]
    point = boot_statistics(*map(list, zip(*kept, strict=True)), kind) if kept else high
    return point, {name: (low[name], high[name]) for name in STATISTICS}


def judge_boot(probe: str, trace: str, meta: dict) -> Boot:
    """One boot's statistics from the probe's output and the trace."""
    tid, cpus, samples = parse_probe(probe, meta["reps"])
    if cpus != meta["cpus"]:
        raise Invalid(f"the probe ran on {cpus} CPUs, not {meta['cpus']}")
    lines = trace.splitlines()
    begun, ended = trace_markers(lines)
    if begun > min(s.deadline for s in samples) or ended + CLOCK_TOLERANCE_NS < max(
        s.stamp for s in samples
    ):
        raise Invalid("the trace does not cover the run from its first sample to its last")
    observed = observe_expiries(samples, lines, tid)
    # The deadline is the programmed one from here on; a sample whose expiry
    # was not observed is unknown.
    samples = [
        dataclasses.replace(sample, uncertainty=-1)
        if seen is None
        else dataclasses.replace(sample, deadline=seen[0], uncertainty=0)
        for sample, seen in zip(samples, observed, strict=True)
    ]
    splits = split_samples(samples, parse_trace(lines, tid))
    values = {
        "expiry": [0 if seen is None else seen[1] - seen[0] for seen in observed],
        **{
            name: [getattr(split, name) for split in splits]
            for name in ("latency", "scheduling", "lateness")
        },
    }
    tables, bounds = {}, {}
    for name, chosen in values.items():
        tables[name] = {}
        for kind in range(len(KINDS)):
            tables[name][kind], ranges = bounded_statistics(samples, chosen, kind)
            if name == "expiry":
                bounds[kind] = ranges
    tables["delivery"] = {}
    for kind in range(len(KINDS)):
        woken = [
            (sample, split.delivery)
            for sample, split in zip(samples, splits, strict=True)
            if sample.kind == kind and known(sample) and split.delivery is not None
        ]
        tables["delivery"][kind] = (
            boot_statistics(*map(list, zip(*woken, strict=True)), kind)
            if woken
            else dict.fromkeys(STATISTICS, math.nan)
        )
    missing, peak = {}, dict.fromkeys(range(len(KINDS)), 0)
    for sample, split in zip(samples, splits, strict=True):
        if known(sample):
            peak[sample.kind] = max(peak[sample.kind], split.lateness)
        else:
            missing[sample.kind, sample.rep] = missing.get((sample.kind, sample.rep), 0) + 1
    return Boot(
        arm=meta["arm"],
        block=meta["block"],
        position=meta["position"],
        engine=meta["engine"],
        cpus=meta["cpus"],
        uname=meta.get("uname", ""),
        peak=peak,
        bounds=bounds,
        missing=missing,
        **tables,
    )


def load_boot(directory: pathlib.Path) -> Boot:
    meta = json.loads((directory / "boot.json").read_text())
    check_trace_run((directory / "run.txt").read_text(errors="replace"), meta["cpus"])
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


def robust_verdicts(lows: list[float], highs: list[float]) -> tuple[str, str]:
    """The bound and change verdicts that hold for every block difference
    between its low and its high.  The interval's upper end is convex and its
    lower end concave in the differences, so their extremes are at the corners."""
    if sum(low != high for low, high in zip(lows, highs, strict=True)) > MAX_OPEN_BLOCKS:
        return "UNDECIDED", "NONE"
    choices = [{low, high} for low, high in zip(lows, highs, strict=True)]
    ends = [interval(list(corner))[1:] for corner in itertools.product(*choices)]
    lowest, highest = min(low for low, _ in ends), max(high for _, high in ends)
    return bound_verdict(lowest, highest), change_verdict(lowest, highest)


def box_differences(boots: list[Boot], kind: int, statistic: str) -> tuple[list, list]:
    """Each block difference's least and greatest value over the left-out ones."""

    def differences(of_b: int, of_a: int) -> list[float]:
        return block_differences(
            boots,
            lambda boot: boot.bounds[kind][statistic][of_b if boot.arm == "B" else of_a],
        )

    return differences(0, 1), differences(1, 0)


def judge_row(boots: list[Boot], kind: int, statistic: str) -> dict | None:
    """The row of one kind and statistic, or None with fewer than two blocks."""
    differences = mean_difference(boots, "expiry", kind, statistic)
    if len(differences) < 2:
        return None
    mean, low, high = interval(differences)
    beside = {
        name: statistics.mean(mean_difference(boots, table, kind, statistic))
        for name, table in (
            ("return", "latency"),
            ("delivery", "delivery"),
            ("scheduling", "scheduling"),
            ("lateness", "lateness"),
        )
    }
    blocks = complete_blocks(boots)
    judged = [b for b in boots if b.block in blocks]
    peaks = {arm: max(b.peak[kind] for b in judged if b.arm == arm) for arm in "AB"}
    bound, change = robust_verdicts(*box_differences(boots, kind, statistic))
    return {
        "engine": boots[0].engine,
        "cpus": boots[0].cpus,
        "kind": KINDS[kind],
        "statistic": statistic,
        "blocks": len(differences),
        "missing": sum(n for b in judged for (k, _), n in b.missing.items() if k == kind),
        "mean_ms": mean / 1e6,
        "low_ms": low / 1e6,
        "high_ms": high / 1e6,
        **{f"{name}_mean_ms": value / 1e6 for name, value in beside.items()},
        "peak_a_ms": peaks["A"] / 1e6,
        "peak_b_ms": peaks["B"] / 1e6,
        "bound": bound,
        "change": change,
    }


def complete_blocks(boots: list[Boot]) -> set[int]:
    """The blocks of one cell that have all four boots."""
    return {
        block
        for block in {boot.block for boot in boots}
        if sorted(b.position for b in boots if b.block == block) == [1, 2, 3, 4]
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


def boot_name(engine: str, cpus: int, block: int, position: int, arm: str) -> str:
    return f"{engine}-{cpus}-b{block:02d}-{position}{arm}"


def load_manifest(directory: pathlib.Path) -> dict:
    try:
        manifest = json.loads((directory / MANIFEST).read_text())
    except FileNotFoundError:
        raise Refused(f"no {MANIFEST}: the directory is not a planned comparison") from None
    except ValueError as error:
        raise Refused(f"{MANIFEST} cannot be read: {error}") from None
    for field, value in (
        ("format", MANIFEST_FORMAT),
        ("bound_ns", BOUND_NS),
        ("samples", SAMPLES),
    ):
        if manifest.get(field) != value:
            raise Refused(f"{MANIFEST} has {field} {manifest.get(field)!r}, not {value!r}")
    required = manifest.get("required")
    if not required or not set(required) <= set(STATISTICS):
        raise Refused(f"{MANIFEST} requires {required!r}, not some of {STATISTICS}")
    if not manifest.get("cells") or manifest.get("blocks", 0) < 1:
        raise Refused(f"{MANIFEST} plans no cell or no block")
    return manifest


def check_boot(manifest: dict, name: str, meta: dict) -> None:
    """Refuses a boot that the plan does not hold or that ran other inputs."""
    try:
        cell = [meta["engine"], meta["cpus"]]
        block, position, arm = meta["block"], meta["position"], meta["arm"]
        planned = (
            cell in manifest["cells"]
            and 1 <= block <= manifest["blocks"]
            and 1 <= position <= 4
            and arm == ORDERS[block % 2][position - 1]
            and name == boot_name(*cell, block, position, arm)
        )
        if not planned:
            raise Refused(f"{name}: the plan holds no such boot")
        if meta["launcher_sha256"] != manifest["arms"][arm]["launcher_sha256"]:
            raise Refused(f"{name}: ran another launcher than arm {arm} of the plan")
        for field in BOOT_FIELDS:
            if meta[field] != manifest[field]:
                raise Refused(f"{name}: ran with another {field} than the plan")
    except KeyError as missing:
        raise Refused(f"{name}: boot.json lacks {missing}") from None


def load_attempts(directory: pathlib.Path) -> list[dict]:
    """The runner's record of the boots it started and how they ended.  A line
    a killed runner left half written counts as a failure of the harness."""
    try:
        text = (directory / ATTEMPTS).read_text(errors="replace")
    except FileNotFoundError:
        return []
    attempts = []
    for line in text.splitlines():
        try:
            attempts.append(json.loads(line))
        except ValueError:
            attempts.append({"event": "failed", "category": "harness", "reason": "a torn record"})
    return attempts


def load_comparison(directory: pathlib.Path) -> tuple[dict, list[Boot], list[dict]]:
    """The plan, the finished boots and the attempts, checked against the plan."""
    manifest = load_manifest(directory)
    boots = []
    for path in sorted(directory.glob("*/boot.json")):
        if path.parent.name.endswith(".partial"):
            continue
        meta = json.loads(path.read_text())
        check_boot(manifest, path.parent.name, meta)
        boots.append(load_boot(path.parent))
    for engine, cpus in manifest["cells"]:
        for arm in "AB":
            names = {b.uname for b in boots if (b.engine, b.cpus, b.arm) == (engine, cpus, arm)} - {
                ""
            }
            if len(names) > 1:
                raise Refused(f"arm {arm} booted different kernels: {sorted(names)}")
    return manifest, boots, load_attempts(directory)


@dataclasses.dataclass(frozen=True)
class Verdict:
    status: int
    reasons: list[str]
    rows: list[dict]
    notes: list[str]


def left_out(boots: list[Boot]) -> list[str]:
    """The left-out samples, per cell, arm, timer kind and repetition."""
    counts: dict = {}
    for boot in boots:
        for (kind, rep), number in boot.missing.items():
            key = boot.engine, boot.cpus, boot.arm, kind, rep
            counts[key] = counts.get(key, 0) + number
    return [
        f"left out: {engine} {cpus} arm {arm} {KINDS[kind]} repetition {rep}: {number} samples"
        for (engine, cpus, arm, kind, rep), number in sorted(counts.items())
    ]


def judge_comparison(
    manifest: dict, boots: list[Boot], attempts: list[dict], exploratory: bool = False
) -> Verdict:
    required = manifest["required"]
    rows, failed, open_ = [], [], []
    for engine, cpus in manifest["cells"]:
        chosen = [b for b in boots if (b.engine, b.cpus) == (engine, cpus)]
        complete = complete_blocks(chosen)
        whole = complete == set(range(1, manifest["blocks"] + 1))
        if not whole:
            open_.append(f"{engine} {cpus}: {len(complete)} of {manifest['blocks']} blocks")
        for kind in range(len(KINDS)):
            for statistic in STATISTICS:
                row = judge_row(chosen, kind, statistic) if chosen else None
                wanted = statistic in required
                if row is None:
                    if wanted:
                        open_.append(f"{engine} {cpus} {KINDS[kind]} {statistic}: not judged")
                    continue
                row["required"] = "yes" if wanted else "no"
                rows.append(row)
                if not wanted:
                    continue
                name = f"{engine} {cpus} {KINDS[kind]} {statistic}"
                if row["bound"] == "EXCEEDS" and whole and not exploratory:
                    failed.append(f"{name} EXCEEDS")
                elif row["bound"] != "WITHIN":
                    open_.append(f"{name} {row['bound']}")
    notes = left_out(boots)
    for attempt in attempts:
        if attempt.get("event") != "failed":
            continue
        line = (
            f"failed attempt {attempt.get('boot', '?')} ({attempt.get('category')}): "
            f"{attempt.get('reason')}"
        )
        notes.append(line)
        if attempt.get("category") == "fatal":
            failed.append(line)
        elif attempt.get("category") != "harness":
            open_.append(line)
    if exploratory:
        open_.insert(0, "EXPLORATORY: judged on a subset, decides nothing")
    if failed:
        return Verdict(FAIL, failed, rows, notes)
    return Verdict(INCONCLUSIVE if open_ else PASS, open_, rows, notes)


def report(verdict: Verdict) -> None:
    reasons = "" if verdict.status == PASS else ": " + "; ".join(verdict.reasons[:8])
    more = len(verdict.reasons) - 8
    print(f"VERDICT {VERDICTS[verdict.status]}{reasons}" + (f"; {more} more" if more > 0 else ""))
    if verdict.rows:
        columns = list(verdict.rows[0])
        print("\t".join(columns))
        for row in verdict.rows:
            print(
                "\t".join(
                    f"{row[c]:.3f}" if isinstance(row[c], float) else str(row[c]) for c in columns
                )
            )
    for note in verdict.notes:
        print(note)


def blocks_needed(differences: list[float], margin: float = BOUND_NS) -> int:
    """The fewest blocks whose interval half-width, at this spread, is below the margin."""
    spread = statistics.stdev(differences)
    for blocks in range(2, 1000):
        if t95(blocks - 1) * spread / math.sqrt(blocks) <= margin:
            return blocks
    return 1000


def main(arguments: list[str]) -> int:
    exploratory = "--exploratory" in arguments
    rest = [a for a in arguments if a != "--exploratory"]
    if len(rest) != 1 or rest[0].startswith("-"):
        print("usage: timer_latency.py [--exploratory] OUT_DIR", file=sys.stderr)
        return REFUSED
    try:
        manifest, boots, attempts = load_comparison(pathlib.Path(rest[0]))
        verdict = judge_comparison(manifest, boots, attempts, exploratory)
    except Refused as problem:
        print(f"REFUSED: {problem}", file=sys.stderr)
        return REFUSED
    except Early as problem:
        print(f"VERDICT FAIL: {problem}")
        return FAIL
    except (Invalid, OSError, ValueError) as problem:
        print(f"VERDICT INCONCLUSIVE: the evidence cannot be judged: {problem}")
        return INCONCLUSIVE
    report(verdict)
    return verdict.status


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
