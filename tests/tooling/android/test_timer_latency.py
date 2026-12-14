#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The timer latency judge and runner, on synthetic probe output and traces.

The judge (tests/integration/android/timer_latency.py) must charge the timer
with what happens between a deadline and the wake-up and after the switch in,
and with nothing of the time the woken thread waits for a CPU; a shift of one
nanosecond more than the bound must be decided as past it.  Samples whose
deadline is unknown, and runs that did not complete, must not turn into a
verdict.  The probe's handling of its spinners is checked on a host build.
"""

from __future__ import annotations

import contextlib
import gzip
import io
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

# Tests must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True

INTEGRATION = Path(__file__).resolve().parents[2] / "integration/android"
sys.path.insert(0, str(INTEGRATION))
sys.path.insert(0, str(INTEGRATION.parent / "support"))

import run_android_timer_latency as runner  # noqa: E402
import timer_latency as judge  # noqa: E402

TID = 448
MILLISECOND = 1_000_000


def stamp(nanoseconds: int) -> str:
    return f"{nanoseconds // 1_000_000_000:6d}.{nanoseconds % 1_000_000_000 // 1000:06d}"


def switch(time: int, previous: int, state: str, following: int, cpu: int = 0) -> str:
    return (
        f"   spinner-{previous}     [{cpu:03d}] d....   {stamp(time)}: sched_switch: "
        f"prev_comm=a b prev_pid={previous} prev_prio=120 prev_state={state} ==> "
        f"next_comm=CodecLooper next_pid={following} next_prio=104"
    )


def waking(time: int, pid: int, cpu: int = 0) -> str:
    return (
        f"  binder:1-{pid}     [{cpu:03d}] d.h..   {stamp(time)}: sched_waking: "
        f"comm=binder:1 pid={pid} prio=120 target_cpu=000"
    )


def marker(time: int, name: str) -> str:
    return f"      sh-100     [000] .....   {stamp(time)}: tracing_mark_write: {name}"


def run_report(cpus: int = 4) -> str:
    """What a traced run that went well reports."""
    lines = ["probe=0", "[mono]", "cat=0"]
    for cpu in range(cpus):
        lines += [f"cpustats cpu{cpu}", "entries: 9", "overrun: 0", "commit overrun: 0"]
        lines += ["bytes: 0", "dropped events: 0", "read events: 0"]
    return "\n".join([*lines, "tl-done"]) + "\n"


def synthetic(
    reps: int = 2,
    delivery: int = 20_000,
    queued: int = 0,
    after: int = 5_000,
    wobble: int = 0,
) -> tuple[str, str]:
    """A probe's output and its trace: every sample woken `delivery` after its
    deadline, switched in `queued` later and stamped `after` that; the last
    sample of each repetition is `wobble` later still."""
    clock = 100 * MILLISECOND * 1000
    probe, trace = [f"P {TID} 4"], [marker(clock, "tl-start")]
    for rep in range(reps):
        for kind in range(len(judge.KINDS)):
            for index in range(judge.SAMPLES):
                clock += 20 * MILLISECOND
                extra = wobble if index == judge.SAMPLES - 1 else 0
                wake = clock + delivery + extra
                run = wake + queued
                end = run + after
                trace += [
                    switch(clock - MILLISECOND, TID, "S", 7),
                    waking(wake, TID),
                    switch(run, 7, "R+", TID),
                ]
                probe.append(f"S {rep} {kind} {index} {clock} {end} 1 0")
    probe.append(f"E {reps} 4")
    trace.append(marker(end + MILLISECOND, "tl-end"))
    return "\n".join(probe) + "\n", "\n".join(trace) + "\n"


def boot(arm: str, block: int, position: int, **shape) -> judge.Boot:
    probe, trace = synthetic(**shape)
    meta = {"arm": arm, "block": block, "position": position, "engine": "gadgets", "cpus": 4}
    return judge.judge_boot(probe, trace, {**meta, "reps": shape.get("reps", 2)})


def blocks(count: int, candidate: dict, noise: int = 0) -> list[judge.Boot]:
    """`count` blocks whose arm B has the candidate's shape; each boot moves by
    a small, varying amount of up to `noise`."""
    result = []
    for number in range(1, count + 1):
        for position, arm in enumerate(judge.ORDERS[number % 2], 1):
            shape = dict(candidate) if arm == "B" else {}
            shape["delivery"] = (
                shape.get("delivery", 20_000) + (number * 7 + position * 3) % 5 * noise
            )
            result.append(boot(arm, number, position, **shape))
    return result


def row(rows: list[dict], statistic: str = "max", kind: str = "timerfd-once") -> dict:
    return next(r for r in rows if r["statistic"] == statistic and r["kind"] == kind)


class SplitTests(unittest.TestCase):
    def split(self, events: list[str], deadline: int, end: int) -> judge.Split:
        states = judge.parse_trace(events, TID)
        sample = judge.Sample(0, 0, 0, deadline, end, 1, 0)
        return judge.split_samples([sample], states)[0]

    def test_the_wait_for_a_cpu_is_scheduling_and_the_rest_is_the_timer(self) -> None:
        deadline = 10 * MILLISECOND
        split = self.split(
            [
                switch(deadline - MILLISECOND, TID, "S", 7),
                waking(deadline + 30_000, TID),
                switch(deadline + 100_000, 7, "R", TID),
            ],
            deadline,
            deadline + 112_000,
        )
        self.assertEqual(
            (split.lateness, split.scheduling, split.latency), (112_000, 70_000, 42_000)
        )
        self.assertEqual(split.delivery, 30_000)

    def test_a_preemption_after_the_switch_in_is_scheduling(self) -> None:
        deadline = 10 * MILLISECOND
        split = self.split(
            [
                switch(deadline - MILLISECOND, TID, "S", 7),
                waking(deadline + 30_000, TID),
                switch(deadline + 40_000, 7, "R", TID),
                switch(deadline + 50_000, TID, "R+", 7),
                switch(deadline + 90_000, 7, "R", TID),
            ],
            deadline,
            deadline + 100_000,
        )
        self.assertEqual(split.scheduling, 10_000 + 40_000)
        self.assertEqual(split.latency, 50_000)

    def test_time_off_the_cpu_outside_the_wait_is_not_charged(self) -> None:
        deadline = 10 * MILLISECOND
        split = self.split(
            [
                # Preempted while arming, long before the deadline.
                switch(deadline - 5 * MILLISECOND, TID, "R", 7),
                switch(deadline - 4 * MILLISECOND, 7, "R", TID),
                switch(deadline - MILLISECOND, TID, "S", 7),
                waking(deadline + 30_000, TID),
                switch(deadline + 40_000, 7, "R", TID),
                # A wake-up of a running thread changes nothing: the wait for
                # the CPU starts at the switch out that follows.
                waking(deadline + 45_000, TID),
                switch(deadline + 46_000, TID, "R+", 7),
                switch(deadline + 48_000, 7, "R", TID),
            ],
            deadline,
            deadline + 50_000,
        )
        self.assertEqual(
            (split.scheduling, split.latency, split.delivery), (12_000, 38_000, 30_000)
        )

    def test_a_thread_that_never_slept_has_no_delivery(self) -> None:
        deadline = 10 * MILLISECOND
        split = self.split(
            [
                switch(deadline - 100_000, TID, "R", 7),
                switch(deadline + 20_000, 7, "R", TID),
            ],
            deadline,
            deadline + 30_000,
        )
        self.assertIsNone(split.delivery)
        self.assertEqual((split.scheduling, split.latency), (20_000, 10_000))

    def test_clocks_that_differ_are_refused(self) -> None:
        events = [switch(9 * MILLISECOND, TID, "S", 7), waking(10_030_000, TID)]
        states = judge.parse_trace(events, TID)
        with self.assertRaisesRegex(judge.Invalid, "before its deadline"):
            judge.split_samples(
                [judge.Sample(0, 0, 0, 20 * MILLISECOND, 10 * MILLISECOND, 1, 0)], states
            )
        with self.assertRaisesRegex(judge.Invalid, "nothing of the probe's thread"):
            judge.split_samples([judge.Sample(0, 0, 0, 1, 2, 1, 0)], judge.parse_trace([], TID))

    def test_the_trace_is_read_as_the_kernel_prints_it(self) -> None:
        lines = [
            "# tracer: nop",
            "          <idle>-0       [000] d....    13.901838: sched_waking: "
            "comm=binder:413_1 pid=448 prio=120 target_cpu=000",
            "  CodecLooper-1460    [001] d....    13.901900: sched_switch: "
            "prev_comm=CodecLooper prev_pid=1460 prev_prio=104 prev_state=R+ "
            "==> next_comm=binder:413_1 next_pid=448 next_prio=120",
        ]
        states = judge.parse_trace(
            [
                "  x-448     [000] d....    13.901000: sched_switch: prev_comm=x prev_pid=448 "
                "prev_prio=1 prev_state=S ==> next_comm=y next_pid=1 next_prio=1",
                *lines,
            ],
            TID,
        )
        self.assertEqual(
            states,
            [(13_901_000_000, "sleeping"), (13_901_838_000, "waking"), (13_901_900_000, "running")],
        )

    def test_a_probe_that_lost_samples_is_refused(self) -> None:
        probe, _trace = synthetic(reps=1)
        judge.parse_probe(probe, 1)
        with self.assertRaisesRegex(judge.Invalid, "samples"):
            judge.parse_probe(probe.replace("S 0 2 3 ", "X 0 2 3 "), 1)
        with self.assertRaisesRegex(judge.Invalid, "header"):
            judge.parse_probe("", 1)


def uncertain(probe: str, indices: list[int], uncertainty: int, early: int) -> str:
    """The probe's output with those setitimer periodic samples stamped
    `early` before their deadlines, which are known to `uncertainty`."""
    lines = probe.splitlines()
    for index in indices:
        at = next(n for n, line in enumerate(lines) if line.startswith(f"S 0 4 {index} "))
        fields = lines[at].split()
        fields[5], fields[7] = str(int(fields[4]) - early), str(uncertainty)
        lines[at] = " ".join(fields)
    return "\n".join(lines) + "\n"


class UncertaintyTests(unittest.TestCase):
    meta = {"arm": "A", "block": 1, "position": 1, "engine": "jit", "cpus": 4, "reps": 1}

    def test_an_uncertain_deadline_leaves_its_sample_out(self) -> None:
        probe, trace = synthetic(reps=1)
        boot_ = judge.judge_boot(uncertain(probe, [57], 700_000, 288_000), trace, self.meta)
        self.assertEqual(boot_.latency[4]["max"], 25_000)

    def test_an_unreadable_or_inconsistent_window_is_unknown(self) -> None:
        probe, trace = synthetic(reps=1)
        for width in (-1, -5):
            # Stamped 5 ms after the deadline it reports, and 2 ms before it.
            for early in (-5 * MILLISECOND, 2 * MILLISECOND):
                with self.subTest(width=width, early=early):
                    boot_ = judge.judge_boot(uncertain(probe, [57], width, early), trace, self.meta)
                    self.assertEqual(boot_.latency[4]["max"], 25_000)
                    self.assertEqual(boot_.peak[4], 25_000)
                    self.assertEqual(boot_.missing, {(4, 0): 1})

    def test_a_stamp_may_precede_its_deadline_only_as_far_as_it_is_known(self) -> None:
        probe, trace = synthetic(reps=1)
        judge.judge_boot(uncertain(probe, [57], 50_000, 30_000), trace, self.meta)
        with self.assertRaisesRegex(judge.Invalid, "before its deadline"):
            judge.judge_boot(uncertain(probe, [57], 10_000, 30_000), trace, self.meta)


class JudgeTests(unittest.TestCase):
    def test_a_shift_past_the_bound_is_decided(self) -> None:
        past = row(judge.judge(blocks(3, {"delivery": 20_000 + judge.BOUND_NS + 1_000})))
        self.assertEqual((past["bound"], past["change"]), ("EXCEEDS", "WORSE"))
        at = row(judge.judge(blocks(3, {"delivery": 20_000 + judge.BOUND_NS})))
        self.assertEqual(at["bound"], "WITHIN")
        self.assertEqual(at["change"], "WORSE")
        # The probe stamps in nanoseconds: one past the bound is past it.
        exact = row(judge.judge(blocks(3, {"after": 5_000 + judge.BOUND_NS + 1})))
        self.assertEqual((exact["bound"], exact["change"]), ("EXCEEDS", "WORSE"))

    def test_one_nanosecond_past_the_bound_is_past_it(self) -> None:
        self.assertEqual(judge.bound_verdict(judge.BOUND_NS + 1, judge.BOUND_NS + 1), "EXCEEDS")
        self.assertEqual(judge.bound_verdict(judge.BOUND_NS, judge.BOUND_NS), "WITHIN")
        self.assertEqual(judge.bound_verdict(0, judge.BOUND_NS + 1), "UNDECIDED")

    def test_a_shift_among_noise_is_decided(self) -> None:
        rows = judge.judge(blocks(4, {"delivery": 20_000 + 1_300_000}, noise=60_000))
        for name in judge.KINDS:
            with self.subTest(name):
                self.assertEqual(row(rows, kind=name)["bound"], "EXCEEDS")
        self.assertAlmostEqual(row(rows)["mean_ms"], 1.3, delta=0.1)

    def test_equal_arms_are_within_the_bound(self) -> None:
        rows = judge.judge(blocks(4, {}, noise=60_000))
        self.assertEqual({r["bound"] for r in rows}, {"WITHIN"})
        self.assertEqual({r["change"] for r in rows if r["statistic"] == "max"}, {"NONE"})

    def test_a_scheduling_delay_is_not_charged_to_the_timer(self) -> None:
        rows = judge.judge(blocks(3, {"queued": 5 * MILLISECOND}, noise=10_000))
        worst = row(rows)
        self.assertEqual((worst["bound"], worst["change"]), ("WITHIN", "NONE"))
        self.assertAlmostEqual(worst["mean_ms"], 0, delta=0.05)
        self.assertAlmostEqual(worst["scheduling_mean_ms"], 5, delta=0.05)
        self.assertAlmostEqual(worst["lateness_mean_ms"], 5, delta=0.05)

    def test_the_maximum_is_the_median_of_the_repetitions(self) -> None:
        probe, trace = synthetic(reps=3, wobble=MILLISECOND)
        samples = judge.parse_probe(probe, 3)[2]
        values = [
            split.latency
            for split in judge.split_samples(samples, judge.parse_trace(trace.splitlines(), TID))
        ]
        first_rep_spike = [
            v + (7 * MILLISECOND if s.rep == 0 and s.index == 0 else 0)
            for s, v in zip(samples, values, strict=True)
        ]
        self.assertEqual(
            judge.boot_statistics(samples, first_rep_spike, 0)["max"],
            judge.boot_statistics(samples, values, 0)["max"],
        )

    def test_the_maximum_of_three_different_peaks_is_the_middle_one(self) -> None:
        samples = [
            judge.Sample(rep, 0, index, 0, 0, 1, 0) for rep in range(3) for index in range(4)
        ]
        # Peaks of 1, 2 and 9 ms: neither the smallest, the largest nor the mean.
        peaks = {0: 1, 1: 9, 2: 2}
        values = [peaks[s.rep] * MILLISECOND if s.index == 2 else 10_000 for s in samples]
        self.assertEqual(judge.boot_statistics(samples, values, 0)["max"], 2 * MILLISECOND)

    def test_each_quantile_is_its_own(self) -> None:
        samples = [judge.Sample(0, 0, index, 0, 0, 1, 0) for index in range(judge.SAMPLES)]
        found = judge.boot_statistics(samples, [index * index for index in range(96)], 0)
        self.assertEqual(found["p50"], 2256.5)
        self.assertEqual(found["p95"], 8145.25)
        self.assertAlmostEqual(found["p99"], 8845.45)

    def test_the_interval_is_students(self) -> None:
        # Two block differences: mean 300 000, standard error 200 000.
        mean, low, high = judge.interval([100_000.0, 500_000.0])
        self.assertAlmostEqual(mean, 300_000)
        self.assertAlmostEqual(low, 300_000 - 12.706 * 200_000, places=3)
        self.assertAlmostEqual(high, 300_000 + 12.706 * 200_000, places=3)
        self.assertEqual(judge.bound_verdict(low, high), "UNDECIDED")
        # Three: mean 300 000, standard error 100 000 * sqrt(4 / 3).
        _mean, _low, high = judge.interval([100_000.0, 300_000.0, 500_000.0])
        self.assertAlmostEqual(high, 300_000 + 4.303 * 200_000 / 3**0.5, places=3)

    def test_blocks_run_in_their_order(self) -> None:
        boots = blocks(2, {})
        swapped = [judge.dataclasses.replace(b, arm={"A": "B", "B": "A"}[b.arm]) for b in boots]
        with self.assertRaisesRegex(judge.Invalid, "ran"):
            judge.judge(swapped)

    def test_an_interval_needs_two_blocks(self) -> None:
        self.assertEqual(judge.judge(blocks(1, {})), [])
        with self.assertRaises(judge.Invalid):
            judge.interval([1.0])

    def test_the_quantile_and_the_block_count(self) -> None:
        self.assertEqual(judge.t95(5), 2.571)
        self.assertEqual(judge.t95(24), 2.086)
        steady = [0.0, 100_000.0, 0.0, 100_000.0]
        noisy = [0.0, 1_000_000.0, 0.0, 1_000_000.0]
        self.assertLess(judge.blocks_needed(steady), judge.blocks_needed(noisy))
        self.assertGreaterEqual(judge.blocks_needed(steady), 2)


RELEASE = {"name": "r1", "manifest_sha256": "r" * 64}


def manifest(cells=(("jit", 4),), blocks_=2, **changes) -> dict:
    result = {
        "format": judge.MANIFEST_FORMAT,
        "bound_ns": judge.BOUND_NS,
        "samples": judge.SAMPLES,
        "arms": {arm: {"launcher_sha256": arm.lower() * 64} for arm in "AB"},
        "probe_sha256": "p" * 64,
        "release": RELEASE,
        "memory": "4G",
        "reps": 1,
        "spinner": "syscall",
        "cells": [list(cell) for cell in cells],
        "blocks": blocks_,
        "required": list(judge.REQUIRED),
    }
    result.update(changes)
    return result


def write_boot(out: Path, plan: dict, meta: dict, shape: dict) -> Path:
    name = judge.boot_name(
        meta["engine"], meta["cpus"], meta["block"], meta["position"], meta["arm"]
    )
    directory = out / name
    directory.mkdir()
    probe, trace = synthetic(reps=1, **shape)
    (directory / "probe.txt").write_text(probe)
    (directory / "run.txt").write_text(run_report(meta["cpus"]))
    with gzip.open(directory / "trace.txt.gz", "wt") as stream:
        stream.write(trace)
    full = {
        "launcher_sha256": plan["arms"][meta["arm"]]["launcher_sha256"],
        **{field: plan[field] for field in judge.BOOT_FIELDS},
        **meta,
    }
    (directory / "boot.json").write_text(json.dumps(full))
    return directory


def comparison(out: Path, shape=lambda arm, block: {}, plan: dict | None = None) -> dict:
    """Every planned boot of a comparison, each with `shape(arm, block)`."""
    plan = plan or manifest()
    (out / judge.MANIFEST).write_text(json.dumps(plan))
    for engine, cpus in plan["cells"]:
        for block in range(1, plan["blocks"] + 1):
            for position, arm in enumerate(judge.ORDERS[block % 2], 1):
                meta = {
                    "arm": arm,
                    "block": block,
                    "position": position,
                    "engine": engine,
                    "cpus": cpus,
                }
                write_boot(out, plan, meta, shape(arm, block))
    return plan


def run_judge(out: Path, *arguments: str) -> tuple[int, str]:
    printed = io.StringIO()
    with contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
        status = judge.main([*arguments, str(out)])
    return status, printed.getvalue()


def later(milliseconds: int):
    """Arm B's every wake-up later by so much."""
    return lambda arm, block: (
        {"delivery": 20_000 + milliseconds * MILLISECOND} if arm == "B" else {}
    )


def noisy_maximum(arm: str, block: int) -> dict:
    """Peaks that differ by 8 ms between the arms, one way in one block and the
    other way in the next; the median is the same everywhere."""
    return {"wobble": 8 * MILLISECOND if (arm == "B") == (block % 2 == 1) else 0}


class TemporaryComparison(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="timer-latency-")
        self.addCleanup(temporary.cleanup)
        self.out = Path(temporary.name)


class VerdictTests(TemporaryComparison):
    def test_only_every_required_row_within_passes(self) -> None:
        comparison(self.out)
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.PASS, printed)
        self.assertTrue(printed.startswith("VERDICT PASS\n"), printed)

    def test_a_required_row_past_the_bound_fails(self) -> None:
        comparison(self.out, later(2))
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.FAIL, printed)

    def test_a_shifted_median_fails_while_the_maximum_is_undecided(self) -> None:
        def shape(arm, block):
            return {**noisy_maximum(arm, block), **later(2)(arm, block)}

        comparison(self.out, shape)
        _manifest, boots, _attempts = judge.load_comparison(self.out)
        rows = judge.judge_comparison(_manifest, boots, []).rows
        self.assertEqual(row(rows, "max")["bound"], "UNDECIDED")
        self.assertEqual(row(rows, "p50")["bound"], "EXCEEDS")
        self.assertEqual(run_judge(self.out)[0], judge.FAIL)

    def test_an_undecided_required_row_is_inconclusive(self) -> None:
        comparison(self.out, noisy_maximum)
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        self.assertIn("max UNDECIDED", printed)

    def test_only_the_planned_statistics_decide(self) -> None:
        comparison(self.out, noisy_maximum, manifest(required=["p50"]))
        self.assertEqual(run_judge(self.out)[0], judge.PASS)

    def test_the_end_to_end_peaks_are_kept_beside_the_statistic(self) -> None:
        def shape(arm, block):
            return {"wobble": 30 * MILLISECOND} if arm == "B" and block == 1 else {}

        plan = comparison(self.out, shape)
        _manifest, boots, _attempts = judge.load_comparison(self.out)
        first = row(judge.judge_comparison(plan, boots, []).rows, "p50")
        self.assertAlmostEqual(first["peak_a_ms"], 0.025)
        self.assertAlmostEqual(first["peak_b_ms"], 30.025)

    def test_the_end_to_end_peaks_include_the_wait_for_a_cpu(self) -> None:
        def shape(arm, block):
            return {"queued": 7 * MILLISECOND} if arm == "B" else {}

        plan = comparison(self.out, shape)
        _manifest, boots, _attempts = judge.load_comparison(self.out)
        first = row(judge.judge_comparison(plan, boots, []).rows, "p50")
        self.assertAlmostEqual(first["peak_b_ms"], 7.025)
        self.assertAlmostEqual(first["mean_ms"], 0)

    def test_an_unfinished_comparison_is_inconclusive(self) -> None:
        # The third block would fail: two Bs are slow and the last A is missing.
        plan = manifest(blocks_=3)
        comparison(self.out, lambda arm, block: later(5)(arm, block) if block == 3 else {}, plan)
        (self.out / "jit-4-b03-4A" / "boot.json").unlink()
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        self.assertIn("jit 4: 2 of 3 blocks", printed)

    def test_an_exploratory_subset_is_labelled_and_never_passes(self) -> None:
        comparison(self.out, plan=manifest(blocks_=3))
        (self.out / "jit-4-b03-4A" / "boot.json").unlink()
        status, printed = run_judge(self.out, "--exploratory")
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        self.assertIn("EXPLORATORY", printed.splitlines()[0])
        self.assertIn("WITHIN", printed)

    def test_a_cell_that_never_ran_is_not_a_pass(self) -> None:
        plan = manifest(cells=(("jit", 4), ("gadgets", 4)))
        comparison(self.out, plan=plan)
        for directory in self.out.glob("gadgets-*"):
            (directory / "boot.json").unlink()
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        self.assertIn("gadgets 4: 0 of 2 blocks", printed)

    def test_failed_attempts_stay_on_the_record(self) -> None:
        comparison(self.out)
        attempts = self.out / judge.ATTEMPTS
        for category, status in (
            ("harness", judge.PASS),
            ("guest", judge.INCONCLUSIVE),
            ("fatal", judge.FAIL),
        ):
            attempts.write_text(
                json.dumps(
                    {
                        "boot": "jit-4-b01-2B",
                        "event": "failed",
                        "category": category,
                        "reason": "why",
                    }
                )
                + "\n"
            )
            with self.subTest(category):
                result, printed = run_judge(self.out)
                self.assertEqual(result, status, printed)
                self.assertIn("failed attempt jit-4-b01-2B", printed)

    def test_a_timer_that_fired_early_fails(self) -> None:
        comparison(self.out)
        probe = self.out / "jit-4-b01-1A" / "probe.txt"
        lines = probe.read_text().splitlines()
        fields = lines[1].split()
        fields[5] = str(int(fields[4]) - 2 * MILLISECOND)
        lines[1] = " ".join(fields)
        probe.write_text("\n".join(lines) + "\n")
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.FAIL, printed)
        self.assertIn("before its deadline", printed)


def rewrite(path: Path, change) -> None:
    if path.suffix == ".gz":
        with gzip.open(path, "rt") as stream:
            held = stream.read()
        with gzip.open(path, "wt") as stream:
            stream.write(change(held))
    else:
        path.write_text(change(path.read_text()))


class SampleIntegrityTests(TemporaryComparison):
    def leave_out(self, name: str, indices: list[int]) -> None:
        rewrite(self.out / name / "probe.txt", lambda held: uncertain(held, indices, -1, 0))

    def rows(self) -> list[dict]:
        plan, boots, _attempts = judge.load_comparison(self.out)
        return judge.judge_comparison(plan, boots, []).rows

    def test_exclusions_are_reported_by_arm_kind_and_repetition(self) -> None:
        comparison(self.out)
        self.leave_out("jit-4-b01-2B", [3, 9])
        printed = run_judge(self.out)[1]
        self.assertIn("left out: jit 4 arm B setitimer-periodic repetition 0: 2 samples", printed)
        self.assertEqual(row(self.rows(), "p50", "setitimer-periodic")["missing"], 2)

    def test_no_verdict_where_the_left_out_value_could_change_it(self) -> None:
        comparison(self.out)
        self.leave_out("jit-4-b01-2B", [57])
        maximum = row(self.rows(), "max", "setitimer-periodic")
        median = row(self.rows(), "p50", "setitimer-periodic")
        self.assertEqual((maximum["bound"], maximum["change"]), ("UNDECIDED", "NONE"))
        self.assertEqual((median["bound"], median["change"]), ("WITHIN", "NONE"))
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        self.assertIn("setitimer-periodic max UNDECIDED", printed)

    def test_a_shift_that_holds_whatever_was_left_out_still_fails(self) -> None:
        comparison(self.out, later(2))
        self.leave_out("jit-4-b01-2B", [57])
        median = row(self.rows(), "p50", "setitimer-periodic")
        self.assertEqual((median["bound"], median["change"]), ("EXCEEDS", "WORSE"))
        self.assertEqual(run_judge(self.out)[0], judge.FAIL)

    def test_a_verdict_over_too_many_open_blocks_is_not_worked_out(self) -> None:
        differences = [0.0] * (judge.MAX_OPEN_BLOCKS + 1)
        self.assertEqual(judge.robust_verdicts(differences, differences), ("WITHIN", "NONE"))
        higher = [1.0] * len(differences)
        self.assertEqual(judge.robust_verdicts(differences, higher), ("UNDECIDED", "NONE"))
        self.assertEqual(judge.robust_verdicts(differences[:2], higher[:2])[0], "WITHIN")

    def test_every_repetition_and_the_end_line_must_be_there(self) -> None:
        probe, trace = synthetic(reps=1)
        meta = {"arm": "A", "block": 1, "position": 1, "engine": "jit", "cpus": 4, "reps": 1}
        for held, wanted, problem in (
            (probe, 2, "end line"),
            (probe.replace("E 1 4", "E 2 4"), 2, "repetitions"),
            (probe.replace("E 1 4\n", ""), 1, "end"),
            (probe.replace("E 1 4", "E 1 2"), 1, "end line"),
        ):
            with self.subTest(problem=problem), self.assertRaisesRegex(judge.Invalid, problem):
                judge.judge_boot(held, trace, {**meta, "reps": wanted})

    def test_the_trace_must_cover_the_run(self) -> None:
        probe, trace = synthetic(reps=1)
        meta = {"arm": "A", "block": 1, "position": 1, "engine": "jit", "cpus": 4, "reps": 1}
        lines = trace.splitlines()
        first, last = lines[0], lines[-1]
        judge.judge_boot(probe, trace, meta)
        for held, problem in (
            (lines[1:], "marker"),
            (lines[:-1], "marker"),
            ([marker(101_000_000_000, "tl-start"), *lines[1:]], "cover"),
            ([first, *lines[1:-1], marker(101_000_000_000, "tl-end")], "cover"),
        ):
            with self.subTest(problem=problem), self.assertRaisesRegex(judge.Invalid, problem):
                judge.judge_boot(probe, "\n".join(held) + "\n", meta)
        self.assertIn("tl-end", last)

    def test_every_cpu_must_report_that_nothing_was_lost(self) -> None:
        good = run_report()
        judge.check_trace_run(good, 4)
        three = run_report(3)
        for name, bad in {
            "probe": good.replace("probe=0", "probe=21"),
            "clock": good.replace("[mono]\n", ""),
            "copy": good.replace("cat=0", "cat=1"),
            "overrun": good.replace("overrun: 0\ncommit", "overrun: 4\ncommit", 1),
            "commit overrun": good.replace("commit overrun: 0", "commit overrun: 2", 1),
            "dropped": good.replace("dropped events: 0", "dropped events: 1", 1),
            "a CPU is missing": three,
            "a counter is missing": good.replace("dropped events: 0\n", "", 1),
            "another CPU lost": good.replace(
                "tl-done",
                "cpustats cpu4\noverrun: 1\ncommit overrun: 0\ndropped events: 0\ntl-done",
            ),
            "the script stopped": good.replace("tl-done\n", ""),
        }.items():
            with self.subTest(name), self.assertRaises(judge.Invalid):
                judge.check_trace_run(bad, 4)

    def test_the_runs_report_is_checked_again_at_judgement(self) -> None:
        comparison(self.out)
        rewrite(
            self.out / "jit-4-b01-2B" / "run.txt",
            lambda held: held.replace("dropped events: 0", "dropped events: 7", 1),
        )
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        self.assertIn("lost events", printed)


class CollectTests(TemporaryComparison):
    """The traced run on a guest that answers as told."""

    def collect(self, output: str, returncode: int = 0) -> None:
        class Guest:
            def adb_run(self, *arguments: str, timeout: float = 30):
                if arguments[0] == "pull":
                    Path(arguments[2]).write_text("pulled")
                    return SimpleNamespace(returncode=0, stdout="")
                return SimpleNamespace(returncode=returncode, stdout=output)

        runner.collect(Guest(), SimpleNamespace(reps=1, spinner="syscall"), self.out, 4)

    def test_a_good_run_is_pulled(self) -> None:
        self.collect(run_report())
        self.assertEqual((self.out / "trace.txt").read_text(), "pulled")
        self.assertEqual((self.out / "run.txt").read_text(), run_report())

    def test_adb_and_the_trace_steps_must_succeed(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "exited 1"):
            self.collect(run_report(), 1)
        with self.assertRaises(runner.TraceFailed):
            self.collect(run_report(3))
        with self.assertRaises(runner.BootFailed) as raised:
            self.collect(run_report().replace("probe=0", "probe=32"))
        self.assertEqual(raised.exception.category, "guest")
        self.assertFalse((self.out / "probe.txt").exists())


class ProbeSpinnerTests(unittest.TestCase):
    """The probe itself, built for the host on a stand-in for its system calls."""

    @classmethod
    def setUpClass(cls) -> None:
        compiler = shutil.which("c++")
        if not compiler:
            raise unittest.SkipTest("no host C++ compiler")
        temporary = tempfile.TemporaryDirectory(prefix="timer-probe-")
        cls.addClassCleanup(temporary.cleanup)
        cls.shim = Path(temporary.name) / "shim"
        subprocess.run(
            [
                compiler,
                "-std=c++20",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-DTIMER_PROBE_HOST_TEST",
                str(INTEGRATION.parent / "kernel/timer_latency_probe.cpp"),
                str(Path(__file__).with_name("timer_probe_shim.cpp")),
                "-o",
                str(cls.shim),
            ],
            stdin=subprocess.DEVNULL,
            timeout=180,
            check=True,
        )

    def probe(self, *fault: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [str(self.shim), *fault],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )

    def test_spinners_in_order_let_the_probe_start(self) -> None:
        result = self.probe()
        # The stand-in has no timers: the first one is where it stops.
        self.assertEqual(result.returncode, 12)
        self.assertRegex(result.stdout, r"^P \d+ 2\n$")

    def test_a_spinner_that_never_reports_stops_the_probe(self) -> None:
        result = self.probe("affinity")
        self.assertEqual((result.returncode, result.stdout), (31, ""))

    def test_a_spinner_that_ended_stops_the_probe(self) -> None:
        self.assertEqual(self.probe("exit").returncode, 32)


class RefusalTests(TemporaryComparison):
    def change(self, name: str, **fields) -> None:
        path = self.out / name / "boot.json"
        path.write_text(json.dumps({**json.loads(path.read_text()), **fields}))

    def test_a_directory_without_a_plan_is_refused(self) -> None:
        comparison(self.out)
        (self.out / judge.MANIFEST).unlink()
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.REFUSED, printed)

    def test_a_boot_of_other_inputs_is_refused(self) -> None:
        comparison(self.out)
        for field, value in (
            ("launcher_sha256", "c" * 64),
            ("probe_sha256", "q" * 64),
            ("release", {"name": "r2", "manifest_sha256": "s" * 64}),
            ("memory", "8G"),
            ("spinner", "compute"),
            ("reps", 5),
        ):
            path = self.out / "jit-4-b01-2B" / "boot.json"
            held = path.read_text()
            self.change("jit-4-b01-2B", **{field: value})
            with self.subTest(field):
                status, printed = run_judge(self.out)
                self.assertEqual(status, judge.REFUSED, printed)
                self.assertNotIn("VERDICT", printed)
            path.write_text(held)

    def test_a_boot_the_plan_does_not_hold_is_refused(self) -> None:
        comparison(self.out)
        for field, value in (("arm", "A"), ("block", 3), ("cpus", 1), ("position", 3)):
            path = self.out / "jit-4-b01-2B" / "boot.json"
            held = path.read_text()
            self.change("jit-4-b01-2B", **{field: value})
            with self.subTest(field):
                self.assertEqual(run_judge(self.out)[0], judge.REFUSED)
            path.write_text(held)

    def test_one_arm_boots_one_kernel(self) -> None:
        comparison(self.out)
        self.change("jit-4-b01-2B", uname="6.18.1")
        self.change("jit-4-b01-3B", uname="6.18.2")
        status, printed = run_judge(self.out)
        self.assertEqual(status, judge.REFUSED, printed)


class ComparisonRunnerTests(TemporaryComparison):
    """The runner's own loop, with the guest left out."""

    def setUp(self) -> None:
        super().setUp()
        inputs = tempfile.TemporaryDirectory(prefix="timer-latency-arms-")
        self.addCleanup(inputs.cleanup)
        self.arm_a, self.arm_b = Path(inputs.name) / "a", Path(inputs.name) / "b"
        self.arm_a.write_bytes(b"control")
        self.arm_b.write_bytes(b"candidate")
        self.boots: list[str] = []
        self.problem: Exception | None = None

    def fake_boot(self, _options, _adb, _probe, directory: Path, meta: dict, _guests) -> None:
        work = directory.with_name(directory.name + ".partial")
        work.mkdir()
        (work / "run.txt").write_text("what the boot left")
        self.boots.append(directory.name)
        if self.problem is not None:
            problem, self.problem = self.problem, None
            raise problem
        probe, trace = synthetic(reps=1)
        (work / "run.txt").write_text(run_report())
        (work / "probe.txt").write_text(probe)
        with gzip.open(work / "trace.txt.gz", "wt") as stream:
            stream.write(trace)
        meta.update(boot_seconds=1, quiet_seconds=1, load_start="0", load_end="0")
        (work / "boot.json").write_text(json.dumps(meta))
        work.rename(directory)

    def run_runner(self, *extra: str) -> tuple[int, str]:
        def probe(_clang, _lld, scratch: Path) -> Path:
            (scratch / "probe").write_bytes(b"probe")
            return scratch / "probe"

        printed = io.StringIO()
        with (
            mock.patch.object(runner, "build_probe", probe),
            mock.patch.object(runner, "run_boot", self.fake_boot),
            mock.patch.object(runner, "release_identity", lambda _release: RELEASE),
            mock.patch.object(runner.boot_android, "resolve_executable", lambda *_a, **_k: "adb"),
            contextlib.redirect_stdout(printed),
            contextlib.redirect_stderr(printed),
        ):
            status = runner.main(
                [
                    "--arm-a",
                    str(self.arm_a),
                    "--arm-b",
                    str(self.arm_b),
                    "--out",
                    str(self.out),
                    "--blocks",
                    "2",
                    "--reps",
                    "1",
                    "--clang",
                    "clang",
                    "--lld",
                    "lld",
                    *extra,
                ]
            )
        return status, printed.getvalue()

    def test_the_runner_ends_with_the_verdict(self) -> None:
        status, printed = self.run_runner()
        self.assertEqual(status, judge.PASS, printed)
        self.assertEqual(len(self.boots), 8)
        status, printed = self.run_runner()
        self.assertEqual((status, len(self.boots)), (judge.PASS, 8), printed)

    def test_a_run_that_differs_from_the_plan_is_refused(self) -> None:
        self.run_runner()
        for change in ("arm", "spinner", "blocks"):
            with self.subTest(change):
                if change == "arm":
                    self.arm_b.write_bytes(b"rebuilt candidate")
                    status, printed = self.run_runner()
                    self.arm_b.write_bytes(b"candidate")
                elif change == "spinner":
                    status, printed = self.run_runner("--spinner", "compute")
                else:
                    status, printed = self.run_runner("--blocks", "3")
                self.assertEqual(status, judge.REFUSED, printed)
                self.assertEqual(len(self.boots), 8)

    def test_a_failed_boot_is_kept_and_recorded(self) -> None:
        self.problem = runner.BootFailed("guest", "the guest went away")
        status, printed = self.run_runner()
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        kept = self.out / "failed" / "gadgets-4-b01-1A-1"
        self.assertEqual((kept / "run.txt").read_text(), "what the boot left")
        # The retry runs the position again, and the failure stays known.
        status, printed = self.run_runner()
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        self.assertEqual(self.boots.count("gadgets-4-b01-1A"), 2)
        self.assertTrue(kept.is_dir())
        self.assertIn("the guest went away", printed)

    def test_a_guest_fault_fails_the_comparison_for_good(self) -> None:
        self.problem = runner.BootFailed("fatal", "soft lockup")
        self.assertEqual(self.run_runner()[0], judge.FAIL)
        self.assertEqual(self.run_runner()[0], judge.FAIL)

    def test_an_interrupted_boot_is_set_aside_not_deleted(self) -> None:
        self.run_runner()
        boot_ = self.out / "gadgets-4-b01-1A"
        boot_.rename(self.out / "gadgets-4-b01-1A.partial")
        status, printed = self.run_runner()
        self.assertEqual(status, judge.PASS, printed)
        self.assertTrue((self.out / "failed" / "gadgets-4-b01-1A-1" / "boot.json").is_file())
        self.assertIn("interrupted", printed)

    def test_a_timer_the_probe_saw_not_fire_is_fatal(self) -> None:
        for status, category in (("14", "fatal"), ("21", "fatal"), ("12", "guest")):
            with self.subTest(status), self.assertRaises(runner.BootFailed) as raised:
                runner.check_probe_status(f"probe={status}\n")
            self.assertEqual(raised.exception.category, category)
        runner.check_probe_status("probe=0\n")


# A runner whose guest is a sleeping process, stopped where it waits for boot.
DRIVER = """
import contextlib, subprocess, sys, time
from pathlib import Path
sys.dont_write_bytecode = True
integration, out, marker, arm = sys.argv[1:]
sys.path[:0] = [integration, str(Path(integration).parent / "support")]
import run_android_timer_latency as runner

def start_guest(options, adb, private, on_start=None, spawning=contextlib.nullcontext):
    with spawning():
        guest = subprocess.Popen(
            ["sleep", "300"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        if on_start:
            on_start(guest, "127.0.0.1:1")
    Path(marker).write_text(str(guest.pid))
    time.sleep(300)

def build_probe(_clang, _lld, scratch):
    (scratch / "probe").write_bytes(b"probe")
    return scratch / "probe"

runner.home.start_guest = start_guest
runner.build_probe = build_probe
runner.release_identity = lambda _release: {"name": "r1", "manifest_sha256": "r" * 64}
runner.wait_for_memory = lambda: None
runner.sysctl = lambda _name: "0"
runner.boot_android.resolve_executable = lambda *_a, **_k: "adb"
runner.boot_android.disconnect_adb = lambda *_a: None
raise SystemExit(runner.main(["--arm-a", arm, "--out", out, "--clang", "c", "--lld", "l"]))
"""


def group_running(group: int) -> bool:
    try:
        os.killpg(group, 0)
    except ProcessLookupError:
        return False
    return True


class BootingGuest:
    """A guest that answers what a boot asks of it."""

    log = Path("/nonexistent/emulator.log")
    serial = "127.0.0.1:1"

    def shell(self, command: str) -> str:
        return "4\n" if command == "nproc" else ""

    def adb_run(self, *_arguments: str, timeout: float = 30):
        return SimpleNamespace(returncode=0, stdout="")

    def alive(self) -> None:
        pass

    def log_text(self) -> str:
        return ""


class LifecycleTests(TemporaryComparison):
    def setUp(self) -> None:
        super().setUp()
        self.arm = self.out / "arm"
        self.arm.write_bytes(b"control")
        self.comparison = self.out / "comparison"

    def sleeper(self) -> subprocess.Popen:
        process = subprocess.Popen(
            ["sleep", "300"], stdout=subprocess.DEVNULL, start_new_session=True
        )
        self.addCleanup(process.wait, 30)
        self.addCleanup(process.kill)
        return process

    def run_runner(self, start_guest, stop_guest=None) -> tuple[int, str]:
        """The runner and its boot, on a stand-in for the guest."""

        def probe(_clang, _lld, scratch: Path) -> Path:
            (scratch / "probe").write_bytes(b"probe")
            return scratch / "probe"

        def collect(_guest, _options, work: Path, cpus: int) -> None:
            text, trace = synthetic(reps=1)
            (work / "run.txt").write_text(run_report(cpus))
            (work / "probe.txt").write_text(text)
            (work / "trace.txt").write_text(trace)

        patches = [
            mock.patch.object(runner, "build_probe", probe),
            mock.patch.object(runner, "collect", collect),
            mock.patch.object(runner, "release_identity", lambda _release: RELEASE),
            mock.patch.object(runner, "wait_for_memory", lambda: None),
            mock.patch.object(runner, "sysctl", lambda _name: "0"),
            mock.patch.object(runner, "wait_until_quiet", lambda _guest: (0.0, 0.0)),
            mock.patch.object(runner.home, "start_guest", start_guest),
            mock.patch.object(runner.home, "SETTLE_SECONDS", 0),
            mock.patch.object(runner.boot_android, "provision_guest", lambda *_a: None),
            mock.patch.object(runner.boot_android, "disconnect_adb", lambda *_a: None),
            mock.patch.object(runner.boot_android, "resolve_executable", lambda *_a, **_k: "adb"),
        ]
        if stop_guest:
            patches.append(mock.patch.object(runner.boot_android, "stop_guest", stop_guest))
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
            for patch in patches:
                patch.start()
            try:
                status = runner.main(
                    ["--arm-a", str(self.arm), "--out", str(self.comparison), "--blocks", "2"]
                    + ["--reps", "1", "--clang", "c", "--lld", "l"]
                )
            finally:
                for patch in reversed(patches):
                    patch.stop()
        return status, printed.getvalue()

    def booting(self, processes: list):
        def start_guest(_options, _adb, private, on_start, spawning):
            with spawning():
                processes.append((self.sleeper(), private))
                on_start(processes[-1][0], "127.0.0.1:1")
            return BootingGuest()

        return start_guest

    def test_a_terminated_runner_stops_its_guest(self) -> None:
        marker_ = self.out / "guest.pid"
        driver = subprocess.Popen(
            [sys.executable, "-B", "-c", DRIVER]
            + [str(INTEGRATION), str(self.comparison), str(marker_), str(self.arm)],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        record = self.comparison / "guest.json"
        guest, held, alive = 0, None, False
        try:
            deadline = time.monotonic() + 60
            while not (marker_.exists() and marker_.read_text()):
                self.assertIsNone(driver.poll())
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.02)
            guest = int(marker_.read_text())
            held = json.loads(record.read_text()) if record.exists() else None
            driver.send_signal(signal.SIGTERM)
            printed = driver.communicate(timeout=60)[0]
        finally:
            if driver.poll() is None:
                driver.kill()
                driver.communicate(timeout=30)
            if guest and group_running(guest):
                alive = True
                os.killpg(guest, signal.SIGKILL)
        self.assertFalse(alive, "the guest outlived the runner")
        self.assertEqual(driver.returncode, judge.INCONCLUSIVE, printed)
        self.assertIn("stopped by SIGTERM", printed)
        self.assertEqual(held["pid"], guest)
        self.assertFalse(record.exists())
        self.assertFalse(Path(held["private"]).exists())
        self.assertEqual(judge.load_attempts(self.comparison)[-1]["category"], "harness")

    def test_a_signal_is_held_while_a_guest_is_spawned_or_stopped(self) -> None:
        guests = runner.Guests(self.out, "adb")
        before = signal.getsignal(signal.SIGTERM)
        reached = []
        with guests.installed():
            # An unhandled SIGTERM would end the tests themselves.
            self.assertEqual(signal.getsignal(signal.SIGTERM), guests.handle)
            with self.assertRaises(runner.Interrupted):
                with guests.deferred():
                    os.kill(os.getpid(), signal.SIGTERM)
                    time.sleep(0.05)
                    reached.append("end of the spawn")
            self.assertEqual(reached, ["end of the spawn"])
            # A second one leaves the cleanup of the first alone.
            os.kill(os.getpid(), signal.SIGTERM)
            time.sleep(0.05)
        self.assertEqual(signal.getsignal(signal.SIGTERM), before)

    def test_the_guest_is_named_before_a_held_signal_is_let_in(self) -> None:
        order = []

        @contextlib.contextmanager
        def spawning():
            order.append("held")
            yield
            order.append("let in")

        def spawn(*_arguments, **_keywords):
            order.append("spawn")
            return object()

        boot_android = runner.home.boot_android
        parsed = SimpleNamespace(release=None, emulator="emulator")
        options = SimpleNamespace(
            release=None,
            emulator=None,
            adb_port=1,
            cpus=4,
            memory="4G",
            engine="jit",
            boot_timeout=1,
        )
        with (
            mock.patch.object(boot_android, "parse_arguments", return_value=parsed),
            mock.patch.object(boot_android, "resolve_executable"),
            mock.patch.object(boot_android, "release_path"),
            mock.patch.object(boot_android.android_instance, "read_release"),
            mock.patch.object(boot_android, "plan_start"),
            mock.patch.object(boot_android.android_instance, "apply"),
            mock.patch.object(boot_android, "emulator_command", return_value=["emulator"]),
            mock.patch.object(boot_android, "data_capacity"),
            mock.patch.object(boot_android, "wait_for_adb", side_effect=RuntimeError("no adb")),
            mock.patch.object(boot_android, "disconnect_adb"),
            mock.patch.object(boot_android, "stop_guest"),
            mock.patch.object(runner.home.subprocess, "Popen", spawn),
            self.assertRaisesRegex(RuntimeError, "no adb"),
        ):
            runner.home.start_guest(
                options,
                "adb",
                self.out / "private",
                on_start=lambda _process, _serial: order.append("named"),
                spawning=spawning,
            )
        self.assertEqual(order, ["held", "spawn", "named", "let in"])

    def test_a_boot_names_its_guest_until_it_is_reaped(self) -> None:
        processes: list = []
        status, printed = self.run_runner(self.booting(processes))
        self.assertEqual(status, judge.PASS, printed)
        self.assertEqual(len(processes), 8)
        for process, private in processes:
            self.assertIsNotNone(process.poll())
            self.assertFalse(private.exists())
        self.assertFalse((self.comparison / "guest.json").exists())

    def test_a_guest_that_cannot_be_reaped_keeps_its_record(self) -> None:
        def unreaped(_process):
            raise runner.boot_android.LauncherError("did not end after SIGKILL")

        processes: list = []
        status, printed = self.run_runner(self.booting(processes), unreaped)
        self.assertEqual((status, len(processes)), (judge.INCONCLUSIVE, 1), printed)
        process, private = processes[0]
        self.addCleanup(shutil.rmtree, private, ignore_errors=True)
        record = self.comparison / "guest.json"
        self.assertEqual(json.loads(record.read_text())["pid"], process.pid)
        self.assertTrue(private.is_dir())
        self.assertIn(str(private), printed)
        self.assertEqual(judge.load_attempts(self.comparison)[-1]["category"], "harness")
        # While that process group lives nothing runs beside it.
        status, printed = self.run_runner(self.booting(processes))
        self.assertEqual((status, len(processes)), (judge.REFUSED, 1), printed)
        process.kill()
        process.wait(30)
        runner.check_left_behind(self.comparison)
        self.assertFalse(record.exists())

    def test_a_failed_stop_leaves_the_boots_own_failure_on_record(self) -> None:
        def start_guest(_options, _adb, _private, on_start, spawning):
            with spawning():
                on_start(self.sleeper(), "127.0.0.1:1")
            raise runner.boot_android.LauncherError("ADB did not become ready")

        def unreaped(_process):
            raise runner.boot_android.LauncherError("did not end after SIGKILL")

        status, printed = self.run_runner(start_guest, unreaped)
        self.assertEqual(status, judge.INCONCLUSIVE, printed)
        attempt = judge.load_attempts(self.comparison)[-1]
        self.assertEqual(attempt["category"], "guest")
        self.assertIn("ADB did not become ready", attempt["reason"])
        held = json.loads((self.comparison / "guest.json").read_text())
        shutil.rmtree(held["private"], ignore_errors=True)


class RunnerTests(unittest.TestCase):
    def test_arm_b_is_arm_a_unless_named(self) -> None:
        options = runner.parse_arguments(["--arm-a", "a", "--out", "o"])
        self.assertEqual(options.arms, {"A": Path("a"), "B": Path("a")})
        options = runner.parse_arguments(["--arm-a", "a", "--arm-b", "b", "--out", "o"])
        self.assertEqual(options.arms["B"], Path("b"))

    def test_the_trace_is_taken_on_the_probes_clock_and_around_it(self) -> None:
        script = runner.trace_script(5, "syscall")
        order = [
            script.index(part)
            for part in (
                "echo mono > ",
                "sched/sched_switch/enable",
                "sched/sched_waking/enable",
                "echo 1 > /sys/kernel/tracing/tracing_on",
                "echo tl-start > /sys/kernel/tracing/trace_marker",
                f"{runner.PROBE_PATH} 5 syscall",
                "echo tl-end > /sys/kernel/tracing/trace_marker",
                "echo 0 > /sys/kernel/tracing/tracing_on; grep",
                "per_cpu/cpu*",
                "echo tl-done",
            )
        ]
        self.assertEqual(order, sorted(order))

    def test_the_guest_is_waited_for_until_two_idle_windows(self) -> None:
        class Guest:
            def __init__(self, busy: list[int]) -> None:
                self.busy, self.total, self.idle = busy, 0, 0

            def shell(self, _command: str) -> str:
                share = self.busy.pop(0)
                self.total += 100
                self.idle += 100 - share
                return f"cpu  {self.total - self.idle} 0 0 {self.idle} 0 0 0 0 0 0\n"

        # Busy, idle once, busy again, then idle twice.
        guest = Guest([0, 90, 2, 90, 2, 1])
        with mock.patch.object(runner.time, "sleep"):
            share, _waited = runner.wait_until_quiet(guest)
        self.assertEqual(guest.busy, [])
        self.assertLess(share, runner.QUIET_SHARE)

    def test_the_log_of_a_guest_is_read_for_faults(self) -> None:
        for line in (
            "Fatal signal 4 (SIGILL), code 1",
            "traps: app[9] illegal instruction",
            "rcu: INFO: rcu_preempt self-detected stall on CPU",
            "watchdog: BUG: soft lockup - CPU#1 stuck",
        ):
            self.assertTrue(runner.FATAL.search(line), line)
        self.assertFalse(runner.FATAL.search("Boot completed, no SIG"))


if __name__ == "__main__":
    unittest.main()
