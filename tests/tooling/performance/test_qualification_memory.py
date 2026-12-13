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
    "points": {"boot": [60, 90], "steady": [0, 600], "closed": [60, 90], "end": [0, 600]},
}
ANCHORS = {"boot": 1000, "steady": 2000, "closed": 3000, "end": 4000}
AFTER = {"boot": 70, "steady": 100, "closed": 70, "end": 5}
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
    return value


def record(arm, block, run, captures, engine="gadgets", built=None, **extra):
    value = fx.record("session", arm, block, run, {}, engine=engine, built=built, **extra)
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
                    value["takenAt"] = value["anchorAt"] + after
                    value["host"]["at"] = value["takenAt"]

                if outside:
                    self.assert_refused(self.one(move), "outside its window")
                else:
                    self.load(self.one(move))

    def test_a_steady_capture_precedes_the_close(self):
        steady, closed = capture("steady"), capture("closed")
        steady["takenAt"] = steady["host"]["at"] = closed["anchorAt"] + 1
        steady["anchorAt"] = steady["takenAt"] - 100
        runs = [record("B", 1, 1, [steady, closed])]
        self.assert_refused(
            runs,
            "steady capture was taken after the workload closed",
            row("steady", "footprint"),
            row("closed", "footprint"),
        )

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

    def test_every_product_and_engine_holds_memory_at_every_point(self):
        manifest = inputs.load_manifest(fx.PERF / "qualification.json")
        for product, engine in {(m.product, e) for m in manifest.metrics for e in m.engines}:
            rows = {
                (m.point, m.term)
                for m in manifest.metrics
                if m.rule == "memory" and m.product == product and engine in m.engines
            }
            with self.subTest(product=product, engine=engine):
                for point in ("boot", "steady", "closed"):
                    for term in ("footprint", "guest-used"):
                        self.assertIn((point, term), rows)
                self.assertIn(("end", "peak"), rows)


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

    def test_the_memory_verdict_is_recomputed_with_the_companion(self):
        for changes, reason in (
            ({"excessMiB": 50.0}, f"{self.NAME}: the interval does not give LEVEL"),
            ({"excessMiB": None}, f"{self.NAME} is LEVEL without its excess in MiB"),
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
