#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The timer latency judge and runner, on synthetic probe output and traces.

The judge (tests/integration/android/timer_latency.py) must charge the timer
with what happens between a deadline and the wake-up and after the switch in,
and with nothing of the time the woken thread waits for a CPU; a shift of one
nanosecond more than the bound must be decided as past it.
"""

from __future__ import annotations

import contextlib
import gzip
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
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
    probe, trace = [f"P {TID} 4"], []
    clock = 100 * MILLISECOND * 1000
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
    return "\n".join(probe) + "\n", "\n".join(trace) + "\n"


def boot(arm: str, block: int, position: int, **shape) -> judge.Boot:
    probe, trace = synthetic(**shape)
    meta = {"arm": arm, "block": block, "position": position, "engine": "gadgets", "cpus": 4}
    return judge.judge_boot(probe, trace, meta)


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
        judge.parse_probe(probe)
        with self.assertRaisesRegex(judge.Invalid, "samples"):
            judge.parse_probe(probe.replace("S 0 2 3 ", "X 0 2 3 "))
        with self.assertRaisesRegex(judge.Invalid, "header"):
            judge.parse_probe("")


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
    meta = {"arm": "A", "block": 1, "position": 1, "engine": "jit", "cpus": 4}

    def test_an_uncertain_deadline_leaves_its_sample_out(self) -> None:
        probe, trace = synthetic(reps=1)
        boot_ = judge.judge_boot(uncertain(probe, [57], 700_000, 288_000), trace, self.meta)
        self.assertEqual(boot_.latency[4]["max"], 25_000)

    def test_a_boot_with_many_uncertain_deadlines_is_refused(self) -> None:
        probe, trace = synthetic(reps=1)
        with self.assertRaisesRegex(judge.Invalid, "uncertain"):
            judge.judge_boot(uncertain(probe, [1, 2, 3, 4, 5], 700_000, 0), trace, self.meta)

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
        samples = judge.parse_probe(probe)[2]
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

    def test_the_command_reads_the_boots_it_is_given(self) -> None:
        with tempfile.TemporaryDirectory(prefix="timer-latency-") as name:
            out = Path(name)
            for number in (1, 2):
                for position, arm in enumerate(judge.ORDERS[number % 2], 1):
                    directory = out / f"b{number}-{position}{arm}"
                    directory.mkdir()
                    probe, trace = synthetic(
                        reps=1, delivery=20_000 + (2 * MILLISECOND if arm == "B" else 0)
                    )
                    (directory / "probe.txt").write_text(probe)
                    with gzip.open(directory / "trace.txt.gz", "wt") as stream:
                        stream.write(trace)
                    (directory / "boot.json").write_text(
                        json.dumps(
                            {
                                "arm": arm,
                                "block": number,
                                "position": position,
                                "engine": "jit",
                                "cpus": 4,
                            }
                        )
                    )
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                self.assertEqual(judge.main([str(out)]), 1)
            self.assertIn("EXCEEDS", printed.getvalue())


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
                f"{runner.PROBE_PATH} 5 syscall",
                "echo 0 > /sys/kernel/tracing/tracing_on; grep",
            )
        ]
        self.assertEqual(order, sorted(order))

    def test_a_run_that_lost_events_or_failed_is_refused(self) -> None:
        good = (
            "probe=0\n[mono]\ncat=0\nentries: 9\noverrun: 0\ncommit overrun: 0\ndropped events: 0\n"
        )
        runner.check_trace_run(good)
        for bad in (
            good.replace("probe=0", "probe=21"),
            good.replace("[mono]\n", ""),
            good.replace("cat=0", "cat=1"),
            good.replace("overrun: 0\ncommit", "overrun: 4\ncommit"),
            good.replace("dropped events: 0", "dropped events: 1"),
            "probe=0\n[mono]\ncat=0\n",
        ):
            with self.subTest(bad=bad), self.assertRaises(runner.Failure):
                runner.check_trace_run(bad)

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
