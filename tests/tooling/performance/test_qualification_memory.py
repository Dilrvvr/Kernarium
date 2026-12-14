#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The memory rows of a release qualification: their captures and their bar."""

from __future__ import annotations

import copy
import json
import tempfile
import unittest
from pathlib import Path

import qualification_fixtures as fx
from qualification_fixtures import inputs, judge
from test_qualification_receipt import Fixture as CommitFixture
from test_qualification_receipt import commit

MIB = 1 << 20
MEMORY = {
    "worseAtLeastMiB": 8,
    "maxRecordAgeSeconds": 10,
    "points": {"boot": [60, 90], "steady": [0, 600], "closed": [60, 90], "end": [60, 600]},
}
ANCHORS = {"boot": 1000, "steady": 2000, "closed": 3000, "end": 4000}
AFTER = {"boot": 70, "steady": 100, "closed": 70, "end": 70}
INTERVAL = 200  # seconds a steady capture's scored interval lasts
TIGHT = (1.047, 1.048, 1.049, 1.048)


def row(point, term, screen="required", direction=None, **extra):
    identifier = f"{point}-{term}"
    direction = direction or ("higher" if term == "guest-available" else "lower")
    return fx.metric(
        identifier,
        direction,
        margin=0.01,
        rule="memory",
        point=point,
        term=term,
        **{"screen": screen, **extra},
    )


def memory_manifest(*metrics, product="andarium", screens=None, memory=MEMORY, extra=()):
    value = fx.manifest(
        fx.workload("session", 1, list(metrics), product=product),
        *extra,
        screens=screens,
    )
    if memory is not None:
        value["memory"] = memory
    return value


def capture(
    point,
    footprint=2000.0,
    used=600.0,
    peak=None,
    total=3072.0,
    zram=20.0,
    lost=50.0,
    android=True,
):
    """One capture, its sizes in MiB written in each source's own unit."""
    taken = ANCHORS[point] + AFTER[point]
    value = {
        "point": point,
        "anchorAt": ANCHORS[point],
        "takenAt": taken,
        "host": {
            "unit": "B",
            "at": taken - 1,
            "footprint": round(footprint * MIB),
            "peak": round((footprint if peak is None else peak) * MIB),
        },
        "meminfo": {
            "unit": "kB",
            "MemTotal": round(total * 1024),
            "MemAvailable": round((total - used) * 1024),
        },
    }
    if android:
        value["dumpsys"] = {
            "unit": "K",
            "zramPhysical": round(zram * 1024),
            "lostRam": round(lost * 1024),
        }
    if point == "steady":
        value["intervalEndAt"] = ANCHORS[point] + INTERVAL
    return value


def read_at(value, anchor, taken, line=None):
    """value, its event at anchor, read at taken from a line written at line.
    The end of a scored interval moves with the event."""
    if "intervalEndAt" in value:
        value["intervalEndAt"] += anchor - value["anchorAt"]
    value.update(anchorAt=anchor, takenAt=taken)
    value["host"]["at"] = taken if line is None else line
    return value


def record(arm, block, run, captures, engine="gadgets", built=None, name="session", **extra):
    value = fx.record(name, arm, block, run, {}, engine=engine, built=built, **extra)
    captures = copy.deepcopy(captures)
    # Each run reads at moments of its own.
    shift = 10000 * (2 * (2 * (2 * block + run) + (arm == "B")) + (engine == "jit"))
    for entry in captures:
        read_at(
            entry,
            entry["anchorAt"] + shift,
            entry["takenAt"] + shift,
            entry["host"]["at"] + shift,
        )
    value["memory"] = {"build": copy.deepcopy(value["build"]), "captures": captures}
    return value


def paired(levels, point="boot", key="footprint", built=(None, None), **others):
    """Records of paired blocks of ((a1, a2), (b1, b2)) MiB of one term."""
    return [
        record(
            arm,
            number,
            run,
            [capture(point, **{key: block[index][run - 1]}, **others)],
            built=built[index],
        )
        for number, block in enumerate(levels, 1)
        for index, arm in enumerate("AB")
        for run in (1, 2)
    ]


def scaled(level, ratios):
    return [((level, level), (level * ratio, level * ratio)) for ratio in ratios]


class Fixture(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)

    def manifest(self, value):
        return inputs.load_manifest(fx.write(self.directory, "manifest.json", value))

    def judged(self, runs, *metrics, **header):
        return fx.judged(
            self.directory,
            runs,
            memory_manifest(*(metrics or [row("boot", "footprint")])),
            **header,
        )

    def cell(self, report, identifier="boot-footprint"):
        return fx.cell_of(report, f"session/{identifier}")

    def load(self, runs, *metrics, **header):
        product = header.get("product", "andarium")
        value = memory_manifest(*(metrics or [row("boot", "footprint")]), product=product)
        path = fx.write(self.directory, "results.json", fx.results(runs, **header))
        return inputs.load_results([path], self.manifest(value))

    def assert_refused(self, runs, reason, *metrics, **header):
        with self.assertRaisesRegex(inputs.InputError, reason):
            self.load(runs, *metrics, **header)


class BarTests(Fixture):
    def test_a_regression_of_the_size_found_is_worse(self):
        report = self.judged(paired(scaled(2224.0, TIGHT)))
        cell = self.cell(report)
        self.assertEqual(cell.outcome, "WORSE")
        self.assertAlmostEqual(cell.decided.excess, 2224 * 0.048, delta=1)
        self.assertTrue(report.held)
        self.assertRegex(judge.render(report), r"excess \+10\d\.\d MiB")

    def test_available_memory_reads_the_other_way(self):
        metric = row("boot", "guest-available")
        for ratios, outcome in (
            ([2 - ratio for ratio in TIGHT], "WORSE"),
            (list(TIGHT), "BETTER"),
        ):
            with self.subTest(outcome=outcome):
                runs = [
                    record(
                        arm,
                        number,
                        run,
                        [capture("boot", used=3072 - 1000 * (ratio if arm == "B" else 1))],
                    )
                    for number, ratio in enumerate(ratios, 1)
                    for arm in "AB"
                    for run in (1, 2)
                ]
                cell = self.cell(self.judged(runs, metric), "boot-guest-available")
                self.assertEqual(cell.outcome, outcome)
                self.assertEqual(cell.decided.excess > 0, outcome == "WORSE")

    def test_half_a_percent_is_not_worse(self):
        report = self.judged(paired(scaled(2224.0, (1.004, 1.005, 1.006, 1.005))))
        self.assertEqual(self.cell(report).outcome, "LEVEL")
        self.assertFalse(report.held)

    def test_a_large_ratio_under_the_companion_is_not_worse(self):
        metric = row("boot", "guest-used")
        for b, outcome in ((25.0, "LEVEL"), (27.9, "LEVEL"), (28.0, "WORSE"), (30.0, "WORSE")):
            with self.subTest(b=b):
                runs = paired([((20.0, 20.0), (b, b))] * 4, key="used")
                report = self.judged(runs, metric)
                cell = self.cell(report, "boot-guest-used")
                self.assertEqual(cell.outcome, outcome)
                self.assertEqual(report.held, outcome == "WORSE")
                said = "under the 8 MiB a WORSE memory row needs" in judge.render(report)
                self.assertEqual(said, outcome == "LEVEL")

    def test_the_companion_is_the_manifests(self):
        runs = paired([((20.0, 20.0), (25.0, 25.0))] * 4, key="used")
        value = memory_manifest(row("boot", "guest-used"), memory={**MEMORY, "worseAtLeastMiB": 4})
        cell = fx.cell_of(fx.judged(self.directory, runs, value), "session/boot-guest-used")
        self.assertEqual(cell.outcome, "WORSE")

    def test_the_guest_records_zram_and_lost_ram_without_judging_them(self):
        runs = [
            record(
                arm,
                number,
                run,
                [capture("boot", zram=20 if arm == "A" else 500, lost=-5)],
            )
            for number in range(1, 5)
            for arm in "AB"
            for run in (1, 2)
        ]
        report = self.judged(runs, row("boot", "guest-used"))
        self.assertEqual(self.cell(report, "boot-guest-used").outcome, "LEVEL")
        self.assertIn(
            "recorded only: zram A 20 B 500 MiB, Lost RAM A -5 B -5 MiB", judge.render(report)
        )

    def test_the_peak_is_its_own_term(self):
        metric = row("end", "peak")
        runs = paired(scaled(2400.0, TIGHT), point="end", key="peak")
        cell = self.cell(self.judged(runs, metric), "end-peak")
        self.assertEqual(cell.outcome, "WORSE")
        self.assertAlmostEqual(cell.values[0][1], 2400)

    def test_a_peak_read_after_the_end_capture_counts(self):
        end = read_at(capture("end", peak=2400), 5000, 5061)
        runs = [
            record(
                arm,
                number,
                run,
                [end, read_at(capture("closed", peak=peak), 5000, 5065)],
            )
            for number in range(1, 5)
            for arm, peak in (("A", 2400), ("B", 2520))
            for run in (1, 2)
        ]
        report = self.judged(runs, row("closed", "footprint"), row("end", "peak"))
        cell = self.cell(report, "end-peak")
        self.assertEqual(cell.outcome, "WORSE")
        self.assertEqual(cell.decided.excess, 120)
        self.assertTrue(report.held)

    def test_the_peak_is_the_largest_of_the_session_alone(self):
        metrics = [row("end", "peak", engines=["gadgets", "jit"])]
        other = row("closed", "footprint", engines=["gadgets", "jit"])
        value = memory_manifest(*metrics, extra=(fx.workload("scroll", 2, [other]),))

        def session(arm, block, run, peak, engine="gadgets", later=None, **extra):
            yield record(arm, block, run, [capture("end", peak=2400)], engine=engine)
            yield record(
                arm,
                block,
                run,
                [capture("closed", peak=peak)],
                engine=engine,
                name="scroll",
                **(later or {}),
                **extra,
            )

        gates = {gate: True for gate in fx.GATES}
        runs = [
            *session("B", 1, 1, 2520),
            *session("B", 1, 2, 2410),
            *session("B", 2, 1, 2420),
            *session("B", 2, 2, 2300),
            *session("A", 1, 1, 2430),
            *session("B", 1, 1, 2440, engine="jit"),
            *session("A", 1, 2, 9000, later={"void": "disturbed"}),
            *session("A", 2, 1, 9000, later={"gates": {**gates, "scene": False}}),
        ]
        path = fx.write(self.directory, "results.json", fx.results(runs))
        found = inputs.load_results([path], self.manifest(value))
        self.assertEqual(
            {
                (run.engine, run.arm, run.block, run.run): run.values["end-peak"]
                for run in found.runs
                if run.workload == "session"
            },
            {
                ("gadgets", "B", 1, 1): 2520,
                ("gadgets", "B", 1, 2): 2410,
                ("gadgets", "B", 2, 1): 2420,
                ("gadgets", "B", 2, 2): 2400,
                ("gadgets", "A", 1, 1): 2430,
                ("jit", "B", 1, 1): 2440,
                ("gadgets", "A", 1, 2): 2400,
                ("gadgets", "A", 2, 1): 2400,
            },
        )

    def test_each_unit_means_the_same_size(self):
        value = capture("boot", footprint=2000, used=600)
        value["host"].update(unit="MiB", footprint=2000, peak=2000)
        value["meminfo"].update(unit="KiB")
        value["dumpsys"].update(unit="MiB", zramPhysical=20, lostRam=50)
        found = self.load(
            [record("B", 1, 1, [value])],
            row("boot", "footprint"),
            row("boot", "guest-used"),
        )
        (run,) = found.runs
        self.assertEqual(run.values, {"boot-footprint": 2000.0, "boot-guest-used": 600.0})
        self.assertEqual(run.captures["boot"].mib["zramPhysical"], 20.0)

    def test_a_linux_guest_has_no_dumpsys(self):
        linux = fx.build(
            artifacts={"deckarium-image": "20260101-image", "kernel-x86_64": "20260101-kernel"}
        )
        for product, android, built, reason in (
            ("deckarium", False, linux, None),
            ("deckarium", True, linux, "unknown dumpsys"),
            ("andarium", False, None, "missing dumpsys"),
        ):
            with self.subTest(product=product, android=android):
                runs = [
                    record("B", 1, 1, [capture("boot", android=android)], built=built),
                ]
                if reason:
                    self.assert_refused(runs, reason, product=product)
                else:
                    (run,) = self.load(runs, product=product).runs
                    self.assertEqual(run.values, {"boot-footprint": 2000.0})


class CaptureTests(Fixture):
    METRICS = (row("boot", "footprint"),)

    def one(self, edit=None, **changes):
        value = record("B", 1, 1, [capture("boot")])
        if edit is not None:
            edit(value["memory"]["captures"][0])
        value.update(changes)
        return [value]

    def test_a_missing_record_or_point_is_refused(self):
        without = self.one()
        del without[0]["memory"]
        self.assert_refused(without, "missing memory captures")
        other = self.one(lambda c: c.update(capture("closed")))
        self.assert_refused(other, "missing point 'boot'")

    def test_a_stale_record_is_refused(self):
        for offset, stale in ((10, False), (11, True), (-10, False), (-11, True)):
            with self.subTest(offset=offset):
                runs = self.one(lambda c, o=offset: c["host"].update(at=c["takenAt"] - o))
                if stale:
                    self.assert_refused(runs, "stale record")
                else:
                    self.load(runs)

    def test_a_capture_outside_its_window_is_refused(self):
        for after, outside in ((59, True), (60, False), (90, False), (91, True)):
            with self.subTest(after=after):

                def move(value, after=after):
                    anchor = value["anchorAt"]
                    # The line stays inside the window; the read does not.
                    line = anchor + min(max(after, 60), 90)
                    read_at(value, anchor, anchor + after, line)

                if outside:
                    self.assert_refused(self.one(move), "outside its window")
                else:
                    self.load(self.one(move))

    def test_a_steady_capture_and_its_line_precede_the_interval_end(self):
        metric = row("steady", "footprint")
        for tier in ("full", "screen"):
            for taken, line, refused in (
                (199, 198, False),
                (199.9, 199.5, False),
                (200, 199, True),
                (199, 200, True),
                (201, 199, True),
                (203, 202, True),
            ):
                with self.subTest(tier=tier, taken=taken, line=line):
                    value = read_at(capture("steady"), 2000, 2000 + taken, 2000 + line)
                    runs = [record("B", 1, 1, [value])]
                    if refused:
                        self.assert_refused(
                            runs, "not read before its scored interval", metric, tier=tier
                        )
                    else:
                        self.load(runs, metric, tier=tier)

    def test_a_close_is_not_earlier_than_the_interval_end(self):
        metrics = (row("steady", "footprint"), row("closed", "footprint"))
        for close, refused in ((199, True), (200, False), (201, False)):
            with self.subTest(close=close):
                closed = read_at(capture("closed"), 2000 + close, 2000 + close + 70)
                runs = [record("B", 1, 1, [capture("steady"), closed])]
                if refused:
                    self.assert_refused(runs, "closed before its scored interval", *metrics)
                else:
                    self.load(runs, *metrics)

    def test_a_steady_capture_names_its_interval_end(self):
        metrics = (row("steady", "footprint"),)
        for tier in ("full", "screen"):
            with self.subTest(tier=tier):
                runs = [record("B", 1, 1, [capture("steady")])]
                del runs[0]["memory"]["captures"][0]["intervalEndAt"]
                self.assert_refused(runs, "missing intervalEndAt", *metrics, tier=tier)
        self.assert_refused(
            self.one(lambda c: c.update(intervalEndAt=5000)), "unknown intervalEndAt"
        )
        runs = [record("B", 1, 1, [capture("steady")])]
        runs[0]["memory"]["captures"][0]["intervalEndAt"] = 0
        self.assert_refused(runs, "intervalEndAt: 0 must be positive", *metrics)

    def test_a_line_written_outside_the_window_is_refused(self):
        for point, taken, line, outside in (
            ("steady", 0, -1, True),
            ("steady", 2, 1, False),
            ("steady", 0, 0, False),
            ("boot", 60, 59, True),
            ("boot", 60, 60, False),
            ("closed", 60, 59, True),
            ("end", 60, 59, True),
            ("closed", 90, 91, True),
        ):
            with self.subTest(point=point, taken=taken, line=line):
                value = read_at(capture(point), 5000, 5000 + taken, 5000 + line)
                runs = [record("B", 1, 1, [value])]
                if outside:
                    self.assert_refused(runs, "session record was written", row(point, "footprint"))
                else:
                    self.load(runs, row(point, "footprint"))

    def test_the_same_capture_is_not_read_twice(self):
        metric = row("boot", "footprint", engines=["gadgets", "jit"])
        for arm, block, run, engine, changes, refused in (
            ("B", 2, 1, "gadgets", {}, True),
            ("B", 1, 2, "gadgets", {}, True),
            ("A", 1, 1, "gadgets", {}, False),
            ("B", 1, 1, "jit", {}, False),
            ("B", 2, 1, "gadgets", {"void": "disturbed"}, False),
        ):
            with self.subTest(arm=arm, block=block, run=run, engine=engine, changes=changes):
                first = record("B", 1, 1, [capture("boot")])
                again = record(arm, block, run, [capture("boot")], engine=engine, **changes)
                again["memory"]["captures"] = copy.deepcopy(first["memory"]["captures"])
                if refused:
                    self.assert_refused([first, again], "boot capture is another run's", metric)
                else:
                    self.load([first, again], metric)
        for field in ("takenAt", "at"):
            with self.subTest(differs=field):
                first = record("B", 1, 1, [capture("boot")])
                again = record("B", 2, 1, [capture("boot")])
                again["memory"]["captures"] = copy.deepcopy(first["memory"]["captures"])
                entry = again["memory"]["captures"][0]
                (entry if field == "takenAt" else entry["host"])[field] += 1
                self.load([first, again], metric)

    def test_another_build_is_refused(self):
        runs = self.one()
        runs[0]["memory"]["build"] = fx.build("e" * 40)
        self.assert_refused(runs, "of another build than the run: it differs in commit")

    def test_an_unknown_unit_is_refused(self):
        for source, unit in (("host", "GB"), ("meminfo", "pages"), ("dumpsys", "kb")):
            with self.subTest(source=source):
                runs = self.one(lambda c, s=source, u=unit: c[s].update(unit=u))
                self.assert_refused(runs, f"{source}.unit: '{unit}' is not a known unit")

    def test_nothing_the_format_does_not_name_is_carried(self):
        for edit in (
            lambda c: c.update(serial="x"),
            lambda c: c["host"].update(device="x"),
            lambda c: c["meminfo"].update(name="x"),
        ):
            self.assert_refused(self.one(edit), "unknown ")
        runs = self.one()
        runs[0]["memory"]["device"] = "x"
        self.assert_refused(runs, "unknown device")

    def test_impossible_figures_are_refused(self):
        for edit, reason in (
            (lambda c: c["meminfo"].update(MemAvailable=4000 * 1024), "more memory is available"),
            (lambda c: c["host"].update(footprint=0), "of zero"),
            (lambda c: c["host"].update(peak=-1), "must be non-negative"),
            (lambda c: c["dumpsys"].update(zramPhysical=-1), "must be non-negative"),
            (lambda c: c.update(point="idle"), "is not one of"),
        ):
            with self.subTest(reason=reason):
                self.assert_refused(self.one(edit), reason)
        runs = self.one()
        runs[0]["memory"]["captures"] *= 2
        self.assert_refused(runs, "boot repeats")

    def test_memory_values_come_from_captures_alone(self):
        runs = self.one()
        runs[0]["values"] = {"boot-footprint": 1.0}
        self.assert_refused(runs, "a memory value comes from the captures")

    def test_captures_need_memory_rows(self):
        runs = self.one()
        runs[0]["workload"] = "dex2oat"
        value = memory_manifest(
            row("boot", "footprint"), extra=(fx.workload("dex2oat", 2, [fx.metric("dex64")]),)
        )
        loaded = self.manifest(value)
        path = fx.write(self.directory, "results.json", fx.results(runs))
        with self.assertRaisesRegex(inputs.InputError, "take no memory captures"):
            inputs.load_results([path], loaded)

    def test_a_run_that_does_not_count_needs_no_captures(self):
        gates = {gate: True for gate in fx.GATES}
        for changes in (
            {"void": "disturbed"},
            {"gates": {**gates, "scene": False}},
            {"gates": {**gates, "no-memory-kill": False}},
        ):
            with self.subTest(changes=changes):
                runs = self.one(**changes)
                del runs[0]["memory"]
                found = self.load(runs)
                self.assertEqual(found.runs[0].values, {})
                found = self.load(self.one(**changes))
                self.assertEqual(found.runs[0].values, {})

    def test_a_screen_takes_the_points_its_rows_use(self):
        steady = row("steady", "footprint")
        closed = row("closed", "footprint", screen="none")
        runs = [record("B", 1, 1, [capture("steady")])]
        report = self.judged(runs, steady, closed, tier="screen")
        self.assertEqual(
            {cell.name: cell.outcome for cell in report.cells},
            {"session/steady-footprint [gadgets]": "NO-ALERT"},
        )
        self.assertFalse(report.held)
        for screen in ("required", "optional"):
            with self.subTest(screen=screen):
                self.assert_refused(
                    runs,
                    "missing point 'closed'",
                    steady,
                    row("closed", "footprint", screen=screen),
                    tier="screen",
                )

    def test_a_full_run_takes_every_point(self):
        runs = [record("B", 1, 1, [capture("steady")])]
        self.assert_refused(
            runs,
            "missing point 'closed'",
            row("steady", "footprint"),
            row("closed", "footprint", screen="none"),
        )


class ManifestTests(Fixture):
    def test_memory_rows_are_checked(self):
        ratio = fx.metric("dex64", point="boot")
        for value, reason in (
            (memory_manifest(row("boot", "footprint"), memory=None), "need the manifest's memory"),
            (
                memory_manifest(row("boot", "guest-available", direction="lower")),
                "of guest-available, higher is better",
            ),
            (
                memory_manifest(row("boot", "footprint", direction="higher")),
                "of footprint, lower is better",
            ),
            (memory_manifest(row("boot", "peak")), "a row of the point end"),
            (memory_manifest(ratio), "only a memory row has a point and a term"),
            (
                memory_manifest(fx.metric("x", rule="memory", point="boot")),
                "names its point and its term",
            ),
            (
                memory_manifest(
                    row("boot", "footprint"),
                    memory={**MEMORY, "points": {**MEMORY["points"], "boot": [90, 60]}},
                ),
                "window is reversed",
            ),
            (
                memory_manifest(
                    row("boot", "footprint"),
                    memory={**MEMORY, "points": {"boot": [60, 90]}},
                ),
                "missing steady",
            ),
        ):
            with self.subTest(reason=reason), self.assertRaisesRegex(inputs.InputError, reason):
                self.manifest(value)

    def test_the_tracked_memory_rows(self):
        manifest = inputs.load_manifest(fx.PERF / "qualification.json")
        sizes = ("footprint", "guest-used")
        at = {point: [(point, term) for term in sizes] for point in ("boot", "steady", "closed")}
        measured = at["steady"] + at["closed"]
        andarium = dict.fromkeys(
            (
                "aquarium",
                "scene-vulkan",
                "scene-gles",
                "settings-scroll",
                "video-playback",
                "cold-launch",
                "dex2oat",
                "cpu-a64-1",
                "cpu-a64-6",
                "cpu-a32-1",
                "cpu-a32-6",
            ),
            measured,
        )
        andarium["idle-wakeups"] = at["steady"]
        andarium["session-memory"] = at["boot"] + [("end", "peak")]
        deckarium = {"x86-steam": at["boot"] + measured + [("end", "peak")]}
        rows = [m for m in manifest.metrics if m.rule == "memory"]
        found = {}
        for metric in rows:
            for engine in metric.engines:
                key = (metric.product, metric.workload, engine)
                found.setdefault(key, []).append((metric.point, metric.term))
        self.assertEqual(
            {key: sorted(places) for key, places in found.items()},
            {
                (product, workload, engine): sorted(places)
                for product, workloads in (("andarium", andarium), ("deckarium", deckarium))
                for workload, places in workloads.items()
                for engine in inputs.ENGINES
            },
        )
        self.assertEqual({metric.margin for metric in rows}, {0.01})
        # The session's last read is as late as any read after a close.
        windows = manifest.memory.windows
        self.assertGreaterEqual(windows["end"][0], windows["closed"][0])


class ReceiptTests(CommitFixture):
    """A receipt of one timed row and one memory row, the arms' builds as the
    timed rows have them."""

    NAME = "session/boot-guest-used [gadgets]"

    def setUp(self) -> None:
        super().setUp()
        value = fx.manifest(
            fx.workload("dex2oat", 1, [fx.metric("dex64")]),
            fx.workload("session", 2, [row("boot", "guest-used")]),
        )
        value["memory"] = MEMORY
        fx.write(self.repository, inputs.MANIFEST_PATH, value)
        commit(self.repository, "memory rows")

    def session(self, b=25.0, built=None):
        built = built or self.candidate()
        timed = fx.paired([((10.0, 10.0), (8.0, 8.0))] * 4, built=(None, built))
        memory = paired([((20.0, 20.0), (b, b))] * 4, key="used", built=(None, built))
        return fx.write(self.scratch, "session.json", fx.results(timed + memory))

    def memory_row(self):
        rows = json.loads(self.receipt.read_text())["verdicts"]
        (found,) = [entry for entry in rows if entry["workload"] == "session"]
        return found

    def edit_memory_row(self, **changes):
        def edit(value):
            for entry in value["verdicts"]:
                if entry["workload"] == "session":
                    entry.update(changes)

        self.edit_receipt(edit)

    def test_a_receipt_carries_the_memory_rows(self):
        written = self.write_receipt(self.session())
        self.assertEqual(written.returncode, 0, written.stdout + written.stderr)
        found = self.memory_row()
        self.assertEqual((found["outcome"], found["excessMiB"]), ("LEVEL", 5.0))
        self.assert_clears(self.verify())

    def test_a_worse_memory_row_holds_the_release(self):
        written = self.write_receipt(self.session(b=40.0))
        self.assertEqual(written.returncode, 1, written.stdout + written.stderr)
        self.assertEqual(self.memory_row()["outcome"], "WORSE")
        self.assertEqual(json.loads(self.receipt.read_text())["status"], "held")
        self.assert_refused(self.verify(), f"{self.NAME} is WORSE")

    def test_a_receipt_without_a_memory_row_is_incomplete(self):
        self.write_receipt(self.session())
        self.edit_receipt(
            lambda value: value.update(
                verdicts=[r for r in value["verdicts"] if r["workload"] != "session"]
            )
        )
        self.assert_refused(
            self.verify(),
            f"{self.NAME} is absent: the receipt is incomplete without this memory row",
        )

    def test_a_late_steady_read_cannot_clear_a_release(self):
        # An idle row, which records no close. Arm B holds exactly the 8 MiB
        # that holds a release; one B read after the scored interval, when the
        # guest has that memory back, would take the excess under it.
        value = fx.manifest(
            fx.workload("dex2oat", 1, [fx.metric("dex64")]),
            fx.workload("idle", 2, [row("steady", "guest-used")]),
        )
        value["memory"] = MEMORY
        fx.write(self.repository, inputs.MANIFEST_PATH, value)
        commit(self.repository, "an idle row")
        built = self.candidate()
        start = ANCHORS["steady"]

        def measured(late):
            runs = fx.paired([((10.0, 10.0), (8.0, 8.0))] * 4, built=(None, built))
            for number in range(1, 5):
                for arm in "AB":
                    for run in (1, 2):
                        delayed = late and (number, arm, run) == (1, "B", 1)
                        entry = capture("steady", used=600 if arm == "A" or delayed else 608)
                        entry["intervalEndAt"] = start + 75
                        read = start + (78 if delayed else 73)
                        read_at(entry, start, read, read - 1)
                        runs.append(
                            record(
                                arm,
                                number,
                                run,
                                [entry],
                                built=built if arm == "B" else None,
                                name="idle",
                            )
                        )
            return fx.write(self.scratch, "idle.json", fx.results(runs))

        written = self.write_receipt(measured(late=False))
        self.assertEqual(written.returncode, 1, written.stdout + written.stderr)
        self.assert_refused(self.verify(), "idle/steady-guest-used [gadgets] is WORSE")
        self.receipt.unlink()
        written = self.write_receipt(measured(late=True))
        self.assertEqual(written.returncode, 2, written.stdout + written.stderr)
        self.assertIn("not read before its scored interval ended", written.stderr)
        self.assertFalse(self.receipt.exists())

    def test_the_memory_verdict_is_recomputed_with_the_companion(self):
        for changes, reason in (
            ({"excessMiB": 50.0}, f"{self.NAME}: the interval does not give LEVEL"),
            ({"excessMiB": None}, f"{self.NAME} is LEVEL without its excess in MiB"),
            (
                {"excessMiB": None, "modelInvalid": "skew", "outcome": "UNDECIDED"},
                f"{self.NAME} is UNDECIDED without its excess in MiB",
            ),
            ({"outcome": "WORSE"}, f"{self.NAME} is WORSE"),
        ):
            with self.subTest(changes=changes):
                self.write_receipt(self.session())
                self.edit_memory_row(**changes)
                self.assert_refused(self.verify(), reason)

    def test_an_excess_that_is_not_a_number_is_refused(self):
        self.write_receipt(self.session())
        self.edit_memory_row(excessMiB="x")
        found = self.verify()
        self.assertEqual(found.returncode, 2, found.stdout + found.stderr)
        self.assertIn("is not a finite number", found.stderr)


if __name__ == "__main__":
    unittest.main()
