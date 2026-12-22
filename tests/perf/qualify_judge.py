#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge a release performance qualification run, and bind it to a commit.

    qualify_judge.py judge --baseline FILE [--calibration] RESULTS...
    qualify_judge.py receipt --repository TREE --baseline FILE --output FILE RESULTS...
    qualify_judge.py verify-receipt --repository TREE --receipt FILE --product NAME
                                    --baseline FILE --archive-build FILE
    qualify_judge.py check-manifest

qualify_inputs.py owns the file formats. Verdicts are per workload, metric and
engine:

BETTER, LEVEL, WORSE, UNDECIDED
    A paired run. A block's ratio is arm B's mean cost over arm A's, inverted
    where higher is better, so below 1 is better; an audio metric compares
    1 + events per 30 active seconds. The verdict comes from the interval of
    the mean log ratio at 4, 8 or 20 blocks, the first look that decides (WORSE
    at any look holds). A look recorded as having no valid model is UNDECIDED.
    The record names a digest of the look's evidence, which the report prints;
    one that names other evidence is refused and the look keeps its verdict.
    UNDECIDED never fails. A memory row is judged the same way on its MiB,
    except that WORSE also needs arm B to hold at least the manifest's
    worseAtLeastMiB more (less, for available memory) than arm A in the mean
    of the look's blocks; short of that the look is LEVEL.
ALERT
    A floor missed (by a run's value or, for a metric with window checkpoints,
    by any stretch of them), a failed health gate or no progress; the only
    findings a screen gives. NO-ALERT is a screen row with none.
INCOMPLETE
    Required evidence is missing: a pending payload, a margin that is still
    provisional (unless --calibration), too few or unfinished blocks or screen
    values, a run without its gates, values or windows, arm A not being the
    published package, or conditions that do not match.

The receipt binds the verdicts to a clean commit, its accepted artifacts, the
measured build and the baseline; verify-receipt clears it only against the
current published baseline and the archive step's record of the same build.

The exit status is 0 only when no row is WORSE, ALERT or INCOMPLETE and no
model decision is refused (and, in a calibration, every scatter is below its
margin); 1 when a run or a receipt is held, a refused decision included, since
the report is what gives the look's digest; 2 for an input the judge refuses.
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import math
import os
import statistics
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

sys.dont_write_bytecode = True  # no cache files beside the sources
import qualify_inputs as inputs  # noqa: E402

# Blocks at a look, and the Student t of the joint 95 % interval there (the
# 95 % is split over the three looks); PAIRED_T is the single look's 95 %.
LOOKS = tuple(zip(inputs.LOOK_SIZES, (4.857, 3.128, 2.625), strict=True))
PAIRED_T = {4: 3.182, 8: 2.365, 20: 2.093}
OUTCOMES = inputs.OUTCOMES
HOLDING = ("WORSE", "ALERT", "INCOMPLETE")
CLEAR = ("BETTER", "LEVEL", "UNDECIDED")
AUDIO_PERIOD_SECONDS = 30.0
# ln(1 / alpha) of each of the two Poisson upper bounds of the silent audio
# case: alpha is 0.05, split over three looks and two arms.
SILENT_LOG = math.log(120)
MAD_TO_SIGMA = 1.4826
# The accepted artifacts each product embeds: the descriptor that selects one and
# the key that identifies it.
_KERNEL = "kernel/mainline-6.18"
AOT_ARCHIVES_KEY = "LINEAGE24_ACCEPTED_AOT_ARCHIVES"
DESCRIPTORS = {
    "andarium": {
        "android-release": (
            "android/lineage-24/metadata/accepted-release.env",
            "LINEAGE24_ACCEPTED_RELEASE_ID",
        ),
        "android-aot": (
            "android/lineage-24/metadata/accepted-aot.env",
            "LINEAGE24_ACCEPTED_AOT_ARTIFACT_SHA256",
        ),
        "kernel-android": (
            f"{_KERNEL}/artifacts/accepted-android-4k.env",
            "UML_KERNEL_ARTIFACT_RELEASE_ID",
        ),
    },
    "deckarium": {
        "deckarium-image": (
            "tools/rootfs/steam-x86_64/metadata/accepted-release.env",
            "DECKARIUM_IMAGE_ACCEPTED_RELEASE_ID",
        ),
        "kernel-x86_64": (
            f"{_KERNEL}/slices/x86_64/artifacts/accepted-4k.env",
            "UML_KERNEL_ARTIFACT_RELEASE_ID",
        ),
    },
}


class Refused(Exception):
    """A receipt that must not be written, or does not hold."""


# -------------------------------------------------------------------- Rule --


@dataclass(frozen=True)
class Look:
    blocks: int
    joint: tuple[float, float]
    paired: tuple[float, float]
    median: float
    quartiles: tuple[float, float]
    extremes: tuple[float, float]
    wins: int
    spread: str
    verdict: str
    evidence: str = ""
    invalid: str | None = None
    excess: float | None = None


@dataclass
class Cell:
    metric: inputs.Metric
    engine: str
    outcome: str = ""
    ratios: list = field(default_factory=list)
    looks: list = field(default_factory=list)
    decided: Look | None = None
    scatter: float | None = None
    values: list = field(default_factory=list)
    alerts: list = field(default_factory=list)
    reasons: list = field(default_factory=list)
    notes: list = field(default_factory=list)
    refused: list = field(default_factory=list)

    @property
    def name(self) -> str:
        return f"{self.metric.workload}/{self.metric.id} [{self.engine}]"

    @property
    def scattered(self) -> bool:
        return self.scatter is not None and self.scatter >= self.metric.margin


@dataclass
class Report:
    tier: str
    product: str
    calibration: bool
    cells: list

    def ordered(self) -> list:
        """WORSE first; the manifest's order within an outcome."""
        return sorted(self.cells, key=lambda cell: OUTCOMES.index(cell.outcome))

    @property
    def held(self) -> bool:
        failed_calibration = self.calibration and any(cell.scattered for cell in self.cells)
        return failed_calibration or any(
            cell.outcome in HOLDING or cell.refused for cell in self.cells
        )


def classify(low: float, high: float, margin: float) -> str:
    if high < 1:
        return "BETTER"
    if low > 1 + margin:
        return "WORSE"
    if low >= 1 / (1 + margin) and high <= 1 + margin:
        return "LEVEL"
    return "UNDECIDED"


def verdict_of(
    low: float, high: float, margin: float, excess: float | None = None, needs: float = 0.0
) -> str:
    """classify, but a memory row whose mean cost in MiB (excess) is short of
    needs is not WORSE, however large the ratio."""
    verdict = classify(low, high, margin)
    if verdict == "WORSE" and excess is not None and excess < needs:
        return "LEVEL"
    return verdict


def log_interval(logs: list, t: float) -> tuple[float, float]:
    mean = statistics.fmean(logs)
    half = t * statistics.stdev(logs) / math.sqrt(len(logs))
    return math.exp(mean - half), math.exp(mean + half)


def scatter_of(ratios: list) -> float:
    """exp(1.4826 x the median absolute deviation of the log ratios) - 1."""
    logs = [math.log(ratio) for ratio in ratios]
    middle = statistics.median(logs)
    return math.exp(MAD_TO_SIGMA * statistics.median(abs(x - middle) for x in logs)) - 1


def look_at(
    ratios: list,
    t: float,
    margin: float,
    silent_exposure: float | None,
    excess: float | None = None,
    needs: float = 0.0,
) -> Look:
    """One look over these blocks' ratios. silent_exposure, for an audio metric
    with no event in either arm, is the smaller arm's playback in 30 s units;
    excess and needs are a memory row's (see verdict_of)."""
    logs = [math.log(ratio) for ratio in ratios]
    blocks = len(ratios)
    if silent_exposure is None:
        joint = log_interval(logs, t)
        paired = log_interval(logs, PAIRED_T[blocks])
    else:
        bound = 1 + SILENT_LOG / silent_exposure
        joint = paired = (1 / bound, bound)
    q1, median, q3 = statistics.quantiles(ratios, n=4, method="inclusive")
    if max(ratios) < 1:
        spread = "every block better"
    elif min(ratios) > 1:
        spread = "every block worse"
    elif q3 < 1:
        spread = "middle half better"
    elif q1 > 1:
        spread = "middle half worse"
    else:
        spread = "straddles level"
    return Look(
        blocks=blocks,
        joint=joint,
        paired=paired,
        median=median,
        quartiles=(q1, q3),
        extremes=(min(ratios), max(ratios)),
        wins=sum(ratio < 1 for ratio in ratios),
        spread=spread,
        verdict=verdict_of(*joint, margin, excess, needs),
        excess=excess,
    )


def evidence_digest(results, cell: Cell, blocks: int, counted_runs: list) -> str:
    """SHA-256 of what a look rests on: the cell, the conditions and, for each
    counted run of its blocks, the value and the build."""
    metric = cell.metric
    runs = [
        {
            "block": run.block,
            "arm": run.arm,
            "run": run.run,
            "value": run.values[metric.id],
            "build": run.build.record(),
        }
        for run in sorted(counted_runs, key=lambda run: (run.block, run.arm, run.run))
        if run.block <= blocks
    ]
    evidence = {
        "product": results.product,
        "conditions": results.conditions,
        "cell": [metric.workload, metric.id, cell.engine],
        "blocks": blocks,
        "runs": runs,
    }
    canonical = json.dumps(evidence, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(canonical.encode()).hexdigest()


def gate_failure(run: inputs.Run, validity: tuple, health: tuple) -> str | None:
    """Why a run does not count, or None."""
    if run.void is not None:
        return f"voided: {run.void}"
    for gate in validity:
        if run.gates.get(gate) is not True:
            return f"gate {gate} not passed"
    for gate in health:
        if gate not in run.gates:
            return f"gate {gate} missing"
    return None


def floor_miss(floor: tuple, value: float, p95: float | None) -> str | None:
    kind, limit = floor
    if kind == "alertBelow" and value < limit:
        return f"{value:g} is below the floor of {limit:g}"
    if kind == "alertAtLeast" and value >= limit:
        return f"{value:g} reaches the floor of {limit:g}"
    if kind == "alertAboveBaselineP95Times" and p95 is not None and value > limit * p95:
        return f"{value:g} is beyond {limit:g} times the baseline p95 {p95:g}"
    return None


def window_gap(stretches: tuple | None, sizes: tuple) -> str | None:
    """Why the window evidence of a run is incomplete, or None."""
    if not stretches:
        return "no window evidence for this metric"
    if any(len(stretch) < sizes[0] for stretch in stretches):
        return f"a window stretch of fewer than {sizes[0]} checkpoints"
    return None


def window_miss(stretches: tuple, limit: float, sizes: tuple) -> str | None:
    """The slowest run of consecutive checkpoints below the floor, or None."""
    worst = None
    for stretch in stretches:
        for size in range(sizes[0], min(sizes[1], len(stretch)) + 1):
            for start in range(len(stretch) - size + 1):
                part = stretch[start : start + size]
                rate = sum(count for _, count in part) / sum(seconds for seconds, _ in part)
                if rate < limit and (worst is None or rate < worst[0]):
                    worst = (rate, size)
    if worst is None:
        return None
    rate, size = worst
    return f"{size} steady checkpoints run at {rate:.3g}/s, below the floor of {limit:g}"


def arm_builds(results: inputs.Results) -> dict:
    return {
        arm: {run.build for run in results.runs if run.arm == arm and run.void is None}
        for arm in ("A", "B")
    }


def run_reasons(baseline, results: inputs.Results, calibration: bool) -> list:
    """What makes the whole run's comparison unusable."""
    builds = arm_builds(results)
    reasons = [
        f"arm {arm} holds {len(found)} different builds"
        for arm, found in builds.items()
        if len(found) > 1
    ]
    if baseline is not None:
        if baseline.product != results.product:
            reasons.append(f"the baseline is of {baseline.product}")
        if baseline.conditions != results.conditions:
            reasons.append("the baseline was measured under other conditions than these runs")
    if results.tier != "full" or any(len(found) != 1 for found in builds.values()):
        return reasons
    first, second = (next(iter(builds[arm])) for arm in ("A", "B"))
    if calibration:
        if first != second:
            raise inputs.InputError("a calibration compares one build with itself")
        return reasons
    if first == second:
        reasons.append("arms A and B are the same build")
    if baseline is not None and first != baseline.build:
        differs = ", ".join(first.differences(baseline.build))
        reasons.append(f"arm A is not the published package: it differs in {differs}")
    return reasons


def required_values(manifest, results, metric) -> int:
    """How many counting runs of each engine a screen must hold for this metric;
    0 for a row the screen only takes along."""
    profile = manifest.screen_profiles[results.screen_profile]
    if metric.screen == "none":
        return 0
    return profile.get(metric.workload, 1 if metric.screen == "required" else 0)


def judge_cell(manifest, baseline, results, metric, engine, calibration, shared) -> Cell | None:
    """The verdict of one metric on one engine, or None for a screen row that
    is not required and was not measured."""
    cell = Cell(metric, engine)
    runs = [r for r in results.runs if r.workload == metric.workload and r.engine == engine]
    screen = results.tier == "screen"
    needed = required_values(manifest, results, metric) if screen else 0
    if screen and not needed and not runs:
        return None
    if metric.pending is not None:
        cell.reasons.append(f"payload pending: {metric.pending}")
    cell.reasons.extend(shared)

    p95 = None
    if metric.floor is not None and metric.floor[0] == "alertAboveBaselineP95Times":
        entry = baseline.entries.get(metric.baseline_entry(engine)) if baseline else None
        if entry is not None and "p95" in entry:
            p95 = entry["p95"]
        elif calibration:
            cell.notes.append("no baseline p95 yet: the completion floor is not applied")
        else:
            cell.reasons.append("the baseline has no p95 for this row's floor")

    validity = manifest.validity_gates[metric.workload]
    counted: dict = {}
    counted_runs = []
    excluded = []
    for run in runs:
        for gate in manifest.health_gates:
            if run.gates.get(gate) is False:
                cell.alerts.append(f"{gate} failed ({run.place()})")
        cause = gate_failure(run, validity, manifest.health_gates)
        if cause is None and metric.id not in run.values:
            cause = "no value for this metric"
        if cause is not None:
            excluded.append(f"{run.place()}: {cause}")
            continue
        value = run.values[metric.id]
        events = seconds = 0
        if metric.rule == "audio":
            events, seconds = value["events"], value["activeSeconds"]
            if seconds == 0:
                cell.alerts.append(f"no active playback ({run.place()})")
                continue
            value = events * AUDIO_PERIOD_SECONDS / seconds
            score = 1 + value
        else:
            if value == 0:
                cell.alerts.append(f"no progress: a value of zero ({run.place()})")
                continue
            score = value
        if metric.floor is not None:
            miss = floor_miss(metric.floor, value, p95)
            if miss is not None:
                cell.alerts.append(f"{miss} ({run.place()})")
        if metric.floor_windows is not None:
            stretches = run.windows.get(metric.id)
            miss = window_miss(stretches or (), metric.floor[1], metric.floor_windows)
            if miss is not None:
                cell.alerts.append(f"{miss} ({run.place()})")
            gap = window_gap(stretches, metric.floor_windows)
            if gap is not None:
                excluded.append(f"{run.place()}: {gap}")
                continue
        counted.setdefault((run.block, run.arm), []).append((score, events, seconds))
        counted_runs.append(run)
        cell.values.append((run.arm, value, events, seconds))
    cell.notes.extend(f"not counted, {text}" for text in excluded)
    if metric.term == "guest-used":
        cell.notes.extend(recorded_only(metric.point, counted_runs))

    if screen:
        if len(cell.values) < max(needed, 1):
            cell.reasons.append(
                "no run counts"
                if not cell.values
                else f"{len(cell.values)} of {needed} required values count"
            )
        cell.outcome = "ALERT" if cell.alerts else "INCOMPLETE" if cell.reasons else "NO-ALERT"
        return cell

    if metric.state != "frozen" and not calibration:
        cell.reasons.append("the margin is provisional: calibrate A against A, then freeze it")
    verdict = paired_verdict(manifest, results, runs, counted, counted_runs, cell)
    if cell.reasons:
        cell.decided = None
        verdict = None
    cell.outcome = (
        "WORSE"
        if verdict == "WORSE"
        else "ALERT"
        if cell.alerts
        else "INCOMPLETE"
        if cell.reasons
        else verdict
    )
    return cell


def recorded_only(point: str, runs: list) -> list:
    """What the captures behind a guest-used row record and nothing judges: the
    arms' means, as a note."""
    parts = []
    for key, title in (("zramPhysical", "zram"), ("lostRam", "Lost RAM")):
        arms = []
        for arm in ("A", "B"):
            sizes = [
                run.captures[point].mib[key]
                for run in runs
                if run.arm == arm and key in run.captures[point].mib
            ]
            if sizes:
                arms.append(f"{arm} {statistics.fmean(sizes):.0f}")
        if arms:
            parts.append(f"{title} {' '.join(arms)} MiB")
    return [f"recorded only: {', '.join(parts)}"] if parts else []


def decided_look(looks: list) -> Look | None:
    """The look that decides: a WORSE one holds whatever came before it, else
    the first that is not UNDECIDED."""
    worse = next((look for look in looks if look.verdict == "WORSE"), None)
    return worse or next((look for look in looks if look.verdict != "UNDECIDED"), None)


def paired_verdict(
    manifest, results, runs, counted: dict, counted_runs: list, cell: Cell
) -> str | None:
    """The looks over the leading complete blocks, and the verdict they give;
    None, with the reason recorded, when the evidence is short."""
    metric = cell.metric
    blocks = 0
    while blocks < inputs.MAX_BLOCKS and all(
        len(counted.get((blocks + 1, arm), ())) == manifest.runs_per_arm for arm in ("A", "B")
    ):
        blocks += 1
    arm_events = {"A": [], "B": []}
    arm_seconds = {"A": [], "B": []}
    excesses = []
    for block in range(1, blocks + 1):
        means = {}
        for arm in ("A", "B"):
            records = counted[(block, arm)]
            means[arm] = statistics.fmean(score for score, _, _ in records)
            arm_events[arm].append(sum(events for _, events, _ in records))
            arm_seconds[arm].append(sum(seconds for _, _, seconds in records))
        high, low = ("A", "B") if metric.direction == "higher" else ("B", "A")
        cell.ratios.append(means[high] / means[low])
        excesses.append(means[high] - means[low])
    memory = metric.rule == "memory"
    needs = manifest.memory.worse_at_least_mib if memory else 0.0

    for size, t in LOOKS:
        if size > blocks:
            break
        silent = None
        if metric.rule == "audio" and not any(arm_events[a][n] for a in "AB" for n in range(size)):
            silent = min(sum(arm_seconds[a][:size]) for a in "AB") / AUDIO_PERIOD_SECONDS
        evidence = evidence_digest(results, cell, size, counted_runs)
        excess = statistics.fmean(excesses[:size]) if memory else None
        look = dataclasses.replace(
            look_at(cell.ratios[:size], t, metric.margin, silent, excess, needs),
            evidence=evidence,
        )
        if classify(*look.joint, metric.margin) != look.verdict:
            cell.notes.append(
                f"look {size}: beyond the margin, but {excess:+.1f} MiB is under the"
                f" {needs:g} MiB a WORSE memory row needs"
            )
        decision = results.model_decisions.get((metric.workload, metric.id, cell.engine, size))
        if decision is not None:
            reason, made_on = decision
            if made_on == evidence:
                look = dataclasses.replace(look, verdict="UNDECIDED", invalid=reason)
            else:
                cell.refused.append(f"model decision for look {size}: it names other evidence")
        cell.looks.append(look)
    for size in inputs.LOOK_SIZES:
        decided_on = (metric.workload, metric.id, cell.engine, size)
        if size > blocks and decided_on in results.model_decisions:
            cell.refused.append(f"model decision for look {size}: the runs do not reach it")
    if not cell.looks:
        cell.reasons.append(f"{blocks} complete blocks; the first look needs {LOOKS[0][0]}")
        return None

    cell.scatter = scatter_of(cell.ratios[: cell.looks[-1].blocks])
    decided = decided_look(cell.looks)
    if decided is not None:
        cell.decided = decided
        return decided.verdict
    last = cell.looks[-1]
    begun = max(run.block for run in runs)
    if begun > last.blocks:
        cell.reasons.append(f"blocks past {last.blocks} do not complete the next look")
        return None
    cell.decided = last
    if not cell.reasons:
        following = next((size for size, _ in LOOKS if size > last.blocks), None)
        if following is None and last.invalid is None:
            bound = (last.joint[1] - 1) * 100
            cell.notes.append(f"budget reached: not worse than {bound:.1f} %")
        elif following is None:
            cell.notes.append("budget reached, without a valid model to bound a slowdown")
        else:
            cell.notes.append(f"extend to {following} blocks")
    return "UNDECIDED"


def judge(manifest, baseline, results, calibration: bool = False) -> Report:
    if calibration and results.tier != "full":
        raise inputs.InputError("a calibration is a paired run")
    if baseline is None and not calibration:
        raise inputs.InputError("a baseline is needed")
    shared = run_reasons(baseline, results, calibration)
    cells = []
    for metric in manifest.metrics:
        if metric.product != results.product:
            continue
        if results.tier == "screen" and metric.screen == "none":
            continue
        for engine in metric.engines:
            cell = judge_cell(manifest, baseline, results, metric, engine, calibration, shared)
            if cell is not None:
                cells.append(cell)
    return Report(results.tier, results.product, calibration, cells)


# ------------------------------------------------------------------ Report --


def pair(values: tuple) -> str:
    return f"[{values[0]:.3f}, {values[1]:.3f}]"


def cell_lines(cell: Cell, report: Report, baseline) -> list:
    metric = cell.metric
    lines = [f"{cell.outcome:<10} {cell.name} margin {metric.margin * 100:g} % {metric.state}"]
    if cell.ratios:
        lines.append("    block ratios: " + " ".join(f"{ratio:.3f}" for ratio in cell.ratios))
    if metric.rule == "memory" and cell.values:
        means = []
        for arm in ("A", "B"):
            sizes = [entry[1] for entry in cell.values if entry[0] == arm]
            if sizes:
                means.append(f"{arm} {statistics.fmean(sizes):.1f}")
        lines.append(f"    mean MiB: {', '.join(means)}")
    for look in cell.looks:
        verdict = "" if cell.reasons else f" {look.verdict}"
        if look.invalid:
            verdict += f" (no valid model: {look.invalid})"
        if look.excess is not None:
            verdict += f", excess {look.excess:+.1f} MiB"
        lines.append(
            f"    look {look.blocks}: joint 95 % {pair(look.joint)} paired 95 % "
            f"{pair(look.paired)} median {look.median:.3f} quartiles {pair(look.quartiles)} "
            f"range {pair(look.extremes)} B better in {look.wins}/{look.blocks}, "
            f"{look.spread}{verdict}"
        )
        lines.append(f"    look {look.blocks} evidence {look.evidence}")
    if report.calibration and cell.scatter is not None:
        state = "not below" if cell.scattered else "below"
        lines.append(f"    scatter {cell.scatter * 100:.1f} %, {state} the margin")
    if metric.rule == "audio" and cell.values:
        counts = []
        for arm in ("A", "B"):
            of_arm = [entry for entry in cell.values if entry[0] == arm]
            if of_arm:
                events = sum(entry[2] for entry in of_arm)
                seconds = sum(entry[3] for entry in of_arm)
                counts.append(f"{arm} {events} in {seconds:g} s")
        lines.append("    underruns: " + ", ".join(counts))
    if report.tier == "screen" and cell.values:
        entry = baseline.entries.get(metric.baseline_entry(cell.engine)) if baseline else None
        median = f" (baseline median {entry['median']:g})" if entry else ""
        lines.append("    B: " + " ".join(f"{entry[1]:g}" for entry in cell.values) + median)
    lines.extend(f"    alert: {text}" for text in cell.alerts)
    lines.extend(f"    incomplete: {text}" for text in cell.reasons)
    lines.extend(f"    refused: {text}" for text in cell.refused)
    lines.extend(f"    note: {text}" for text in cell.notes)
    return lines


def render(report: Report, baseline=None) -> str:
    title = f"qualification: {report.product}, {report.tier} tier"
    if report.calibration:
        title += " (calibration: not a release verdict)"
    lines = [title]
    rows = {name: [c.name for c in report.cells if c.outcome == name] for name in OUTCOMES}
    better, worse = rows["BETTER"], rows["WORSE"]
    if worse and len(better) > len(worse):
        lines.append(f"MIXED: better {', '.join(better)}; worse {', '.join(worse)}")
    shown = [name for name in OUTCOMES if rows[name]]
    lines.append("roll-up: " + ", ".join(f"{name} {len(rows[name])}" for name in shown))
    lines.extend(f"  {name}: {', '.join(rows[name])}" for name in shown)
    scattered = [cell.name for cell in report.cells if report.calibration and cell.scattered]
    if scattered:
        lines.append("  scatter not below the margin: " + ", ".join(scattered))
    refused = [cell.name for cell in report.cells if cell.refused]
    if refused:
        lines.append("  model decisions refused: " + ", ".join(refused))
    if report.tier == "full":
        lines.append("ratios are B's cost over A's: below 1 is better")
    for cell in report.ordered():
        lines.extend(cell_lines(cell, report, baseline))
    return "\n".join(lines) + "\n"


# ----------------------------------------------------------------- Receipt --


def git_output(repository: Path, *arguments: str) -> str:
    result = subprocess.run(
        ["git", "-C", str(repository), *arguments],
        check=False,
        capture_output=True,
        text=True,
        stdin=subprocess.DEVNULL,
        timeout=60,
    )
    if result.returncode != 0:
        raise inputs.InputError(f"git {arguments[0]} failed: {result.stderr.strip()}")
    return result.stdout


def clean_checkout(repository: Path) -> tuple[str, str]:
    """The commit and tree of a work tree with nothing uncommitted."""
    if git_output(repository, "status", "--porcelain=v1", "--untracked-files=all"):
        raise Refused("the work tree is not clean")
    commit = git_output(repository, "rev-parse", "HEAD").strip()
    tree = git_output(repository, "rev-parse", "HEAD^{tree}").strip()
    return commit, tree


def accepted_artifacts(repository: Path, product: str) -> dict:
    """The accepted artifacts an application of this commit carries."""
    accepted = {}
    for name, (relative, key) in DESCRIPTORS[product].items():
        values = inputs.contract_checks.parse_assignments(repository / relative, inputs.InputError)
        if name == "android-aot":
            archives = values.get(AOT_ARCHIVES_KEY)
            if archives not in ("yes", "no"):
                raise inputs.InputError(f"{relative} does not say whether archives carry it")
            if archives == "no":
                continue
        if key not in values:
            raise inputs.InputError(f"{relative} does not define {key}")
        accepted[name] = values[key]
    return accepted


def candidate_problems(build: inputs.Build, commit: str, tree: str, accepted: dict) -> list:
    """Why a measured build is not what this commit archives."""
    problems = []
    if (build.commit, build.tree) != (commit, tree):
        problems.append(f"stale build: arm B was built from {build.commit[:10]}, not this commit")
    if build.configuration != "Release":
        problems.append(f"arm B is a {build.configuration} build, not Release")
    if build.unreleasable():
        problems.append(f"arm B was built with {', '.join(build.unreleasable())}")
    carried = dict(build.artifacts)
    stale = sorted(n for n in {*carried, *accepted} if carried.get(n) != accepted.get(n))
    if stale:
        problems.append(f"stale build: arm B does not carry the accepted {', '.join(stale)}")
    return problems


def verdict_row(cell: Cell) -> dict:
    look = cell.decided
    return {
        "workload": cell.metric.workload,
        "metric": cell.metric.id,
        "engine": cell.engine,
        "outcome": cell.outcome,
        "blocks": look.blocks if look else 0,
        "interval": list(look.joint) if look else None,
        "excessMiB": look.excess if look else None,
        "modelInvalid": look.invalid if look else None,
    }


def make_receipt(repository: Path, baseline_path: Path, results_paths: list) -> tuple:
    """The judged report and the receipt binding it to the checkout."""
    commit, tree = clean_checkout(repository)
    manifest = inputs.load_manifest(repository / inputs.MANIFEST_PATH)
    baseline = inputs.load_baseline(baseline_path, manifest)
    results = inputs.load_results(results_paths, manifest)
    if results.tier != "full":
        raise Refused("a screen gives no verdicts; a receipt binds a paired run")
    report = judge(manifest, baseline, results)
    candidates = arm_builds(results)["B"]
    if len(candidates) != 1:
        raise Refused(f"arm B holds {len(candidates)} builds")
    candidate = next(iter(candidates))
    accepted = accepted_artifacts(repository, results.product)
    problems = candidate_problems(candidate, commit, tree, accepted)
    if problems:
        raise Refused("; ".join(problems))
    receipt = {
        "schema": 1,
        "product": results.product,
        "commit": commit,
        "tree": tree,
        "artifacts": accepted,
        "measuredBuild": candidate.record(),
        "manifestSha256": manifest.digest,
        "baselineSha256": baseline.digest,
        "baselineKey": baseline.key,
        "resultsSha256": sorted(results.digests),
        "status": "held" if report.held else "clear",
        "verdicts": [verdict_row(cell) for cell in report.cells],
    }
    return report, receipt


def write_receipt(path: Path, receipt: dict) -> None:
    temporary = None
    try:
        handle, temporary = tempfile.mkstemp(dir=path.parent, prefix=".receipt-")
        with os.fdopen(handle, "w", encoding="utf-8") as stream:
            json.dump(receipt, stream, indent=2, sort_keys=True)
            stream.write("\n")
        os.replace(temporary, path)
    except OSError as failure:
        raise inputs.InputError(f"cannot write {path.name}: {failure.strerror}") from failure
    finally:
        if temporary is not None:
            Path(temporary).unlink(missing_ok=True)


def verdict_problems(manifest, product: str, verdicts: list) -> list:
    """Why the receipt's verdicts do not clear the product's manifest."""
    metrics = {
        (m.workload, m.id, engine): m
        for m in manifest.metrics
        if m.product == product
        for engine in m.engines
    }
    problems = []
    if any(m.state != "frozen" or m.pending is not None for m in metrics.values()):
        problems.append("the manifest still holds provisional margins or pending payloads")
    rows = {}
    for row in verdicts:
        key = (row["workload"], row["metric"], row["engine"])
        name = f"{row['workload']}/{row['metric']} [{row['engine']}]"
        if key not in metrics:
            problems.append(f"{name} is not a cell of {product}")
        elif key in rows:
            problems.append(f"{name} appears twice")
        rows[key] = row
    for key, metric in metrics.items():
        name = f"{key[0]}/{key[1]} [{key[2]}]"
        row = rows.get(key)
        outcome = row["outcome"] if row else "absent"
        memory = metric.rule == "memory"
        if row is None and memory:
            problems.append(f"{name} is absent: the receipt is incomplete without this memory row")
        elif outcome not in CLEAR:
            problems.append(f"{name} is {outcome}")
        elif row["blocks"] not in inputs.LOOK_SIZES or row["interval"] is None:
            problems.append(f"{name} is {outcome} without a completed look")
        elif memory and row["excessMiB"] is None:
            problems.append(f"{name} is {outcome} without its excess in MiB")
        elif row["modelInvalid"] is not None:
            if outcome != "UNDECIDED":
                problems.append(f"{name} is {outcome} from a look with no valid model")
        elif (
            verdict_of(
                *row["interval"],
                metric.margin,
                row["excessMiB"] if memory else None,
                manifest.memory.worse_at_least_mib if memory else 0.0,
            )
            != outcome
        ):
            problems.append(f"{name}: the interval does not give {outcome}")
    return problems


def verify_receipt(
    repository: Path, receipt_path: Path, product: str, baseline_path: Path, archive_path: Path
) -> list:
    """Why the receipt does not clear this checkout's archive against the
    published baseline; empty when it does."""
    commit, tree = clean_checkout(repository)
    manifest = inputs.load_manifest(repository / inputs.MANIFEST_PATH)
    receipt, measured = inputs.load_receipt(receipt_path, manifest)
    baseline = inputs.load_baseline(baseline_path, manifest)
    archive_product, archive = inputs.load_archive_build(archive_path)
    if receipt["product"] != product:
        return [f"the receipt is for {receipt['product']}, not {product}"]
    problems = []
    if (receipt["commit"], receipt["tree"]) != (commit, tree):
        problems.append("the receipt is for another commit")
    accepted = accepted_artifacts(repository, product)
    if receipt["artifacts"] != accepted:
        problems.append("the accepted artifacts differ from the receipt's")
    problems.extend(candidate_problems(measured, commit, tree, accepted))
    if receipt["manifestSha256"] != manifest.digest:
        problems.append("the qualification manifest differs from the receipt's")
    if (baseline.product, baseline.key, baseline.digest) != (
        product,
        receipt["baselineKey"],
        receipt["baselineSha256"],
    ):
        problems.append("the published baseline differs from the receipt's")
    if archive_product != product:
        problems.append(f"the archive's record is of {archive_product}")
    elif archive != measured:
        differs = ", ".join(archive.differences(measured))
        problems.append(f"the archive differs from the measured build in {differs}")
    problems.extend(verdict_problems(manifest, product, receipt["verdicts"]))
    if receipt["status"] != "clear":
        problems.append(f"the receipt's status is {receipt['status']}")
    return problems


# --------------------------------------------------------------------- CLI --


def parser_of() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    judging = commands.add_parser("judge", help="print the verdicts of a run")
    judging.add_argument("--manifest", type=Path, default=inputs.ROOT / inputs.MANIFEST_PATH)
    judging.add_argument("--baseline", type=Path, help="the local baseline file")
    judging.add_argument(
        "--calibration",
        action="store_true",
        help="an A against A run: allows provisional margins and reports scatter",
    )
    judging.add_argument("results", type=Path, nargs="+")
    receipt = commands.add_parser("receipt", help="bind a paired run's verdicts to a commit")
    receipt.add_argument("--repository", type=Path, default=inputs.ROOT)
    receipt.add_argument("--baseline", type=Path, required=True)
    receipt.add_argument("--output", type=Path, required=True)
    receipt.add_argument("results", type=Path, nargs="+")
    verify = commands.add_parser("verify-receipt", help="clear an archive with a receipt")
    verify.add_argument("--repository", type=Path, default=inputs.ROOT)
    verify.add_argument("--receipt", type=Path, required=True)
    verify.add_argument("--product", choices=inputs.PRODUCTS, required=True)
    verify.add_argument("--baseline", type=Path, required=True, help="the published baseline")
    verify.add_argument(
        "--archive-build", type=Path, required=True, help="the archive step's build record"
    )
    check = commands.add_parser("check-manifest", help="check the manifest's schema")
    check.add_argument("--manifest", type=Path, default=inputs.ROOT / inputs.MANIFEST_PATH)
    return parser


def main(argv=None) -> int:
    options = parser_of().parse_args(argv)
    try:
        if options.command == "check-manifest":
            manifest = inputs.load_manifest(options.manifest)
            print(f"{options.manifest.name}: {len(manifest.metrics)} metrics")
            return 0
        if options.command == "judge":
            manifest = inputs.load_manifest(options.manifest)
            baseline = (
                inputs.load_baseline(options.baseline, manifest) if options.baseline else None
            )
            results = inputs.load_results(options.results, manifest)
            report = judge(manifest, baseline, results, options.calibration)
            sys.stdout.write(render(report, baseline))
            return 1 if report.held else 0
        if options.command == "receipt":
            if options.output.resolve().is_relative_to(options.repository.resolve()):
                raise Refused("write the receipt outside the work tree, which must stay clean")
            report, receipt = make_receipt(options.repository, options.baseline, options.results)
            write_receipt(options.output, receipt)
            sys.stdout.write(render(report))
            print(f"receipt: {receipt['status']}")
            return 1 if report.held else 0
        problems = verify_receipt(
            options.repository,
            options.receipt,
            options.product,
            options.baseline,
            options.archive_build,
        )
        for problem in problems:
            print(f"refused: {problem}")
        if not problems:
            print("receipt: clears this commit's archive")
        return 1 if problems else 0
    except Refused as refusal:
        print(f"refused: {refusal}")
        return 1
    except inputs.InputError as failure:
        print(f"qualify_judge: {failure}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
