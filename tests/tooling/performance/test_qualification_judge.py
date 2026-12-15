#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The release qualification judge: the decision rule, the screen and its inputs."""

from __future__ import annotations

import copy
import math
import statistics
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import qualification_fixtures as fx
from qualification_fixtures import inputs, judge

FAST = [((10.0, 10.0), (8.0, 8.0))] * 4
OTHER_PREFIX = {"apple-gpu-ios-device": "2" * 64}
TOOL = fx.PERF / "qualify_judge.py"


class Fixture(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)

    def judged(self, runs, **arguments):
        return fx.judged(self.directory, runs, **arguments)

    def outcome(self, runs, **arguments):
        return fx.cell_of(self.judged(runs, **arguments)).outcome

    def run_tool(self, runs, manifest_value=None, extra=(), header=None):
        paths = [
            fx.write(self.directory, "manifest.json", manifest_value or fx.dex_manifest()),
            fx.write(self.directory, "baseline.json", fx.baseline()),
            fx.write(self.directory, "results.json", fx.results(runs, **(header or {}))),
        ]
        return subprocess.run(
            [sys.executable, "-B", str(TOOL), "judge", "--manifest", str(paths[0])]
            + ["--baseline", str(paths[1]), *extra, str(paths[2])],
            capture_output=True,
            text=True,
            check=False,
            stdin=subprocess.DEVNULL,
            timeout=30,
        )


class DecisionTests(Fixture):
    def test_higher_and_lower_are_reciprocal(self):
        faster = [((10.0, 10.0), (12.5, 12.5))] * 4
        higher = fx.dex_manifest(direction="higher")
        self.assertEqual(self.outcome(fx.paired(faster)), "WORSE")
        cell = fx.cell_of(self.judged(fx.paired(faster), manifest_value=higher))
        self.assertEqual(cell.outcome, "BETTER")
        self.assertEqual([round(ratio, 6) for ratio in cell.ratios], [0.8] * 4)
        swapped = fx.paired([(b, a) for a, b in faster])
        self.assertEqual(self.outcome(swapped, manifest_value=higher), "WORSE")

    def test_a_block_is_the_ratio_of_the_two_run_means(self):
        blocks = [((8.0, 12.0), (20.0, 22.0))] * 4
        cell = fx.cell_of(self.judged(fx.paired(blocks)))
        self.assertEqual(cell.ratios, [2.1] * 4)

    def test_margin(self):
        for ratios, expected in (
            ((0.80, 0.81, 0.80, 0.81), "BETTER"),
            ((1.00, 1.01, 0.99, 1.00), "LEVEL"),
            ((1.05, 1.06, 1.05, 1.06), "LEVEL"),
            ((1.20, 1.21, 1.20, 1.21), "WORSE"),
            ((1.06, 1.16, 1.07, 1.15), "UNDECIDED"),
            ((0.90, 1.10, 0.92, 1.08), "UNDECIDED"),
        ):
            with self.subTest(ratios=ratios):
                self.assertEqual(self.outcome(fx.paired(fx.steady(ratios))), expected)

    def test_margin_bounds(self):
        margin = 0.12
        self.assertEqual(judge.classify(0.8, 0.999, margin), "BETTER")
        self.assertEqual(judge.classify(1.1201, 1.3, margin), "WORSE")
        self.assertEqual(judge.classify(1 / 1.12, 1.12, margin), "LEVEL")
        self.assertEqual(judge.classify(0.89, 1.12, margin), "UNDECIDED")
        self.assertEqual(judge.classify(1.0, 1.13, margin), "UNDECIDED")

    def test_where_equality_with_the_margin_falls(self):
        # The exact bound is not worse. These timings are exactly 15 % apart, but
        # their quotient lands one step above 1.15 in binary and is WORSE.
        self.assertEqual(judge.classify(1.15, 1.15, 0.15), "LEVEL")
        cell = fx.cell_of(
            self.judged(
                fx.paired(fx.steady([1.61 / 1.40] * 4, level=1.0)),
                manifest_value=fx.dex_manifest(margin=0.15),
            )
        )
        self.assertEqual(cell.ratios[0], math.nextafter(1.15, 2))
        self.assertEqual(cell.outcome, "WORSE")

    def test_an_outlier_block_is_kept_and_does_not_decide(self):
        cell = fx.cell_of(
            self.judged(
                fx.paired(fx.steady((2.58, 0.94, 0.94, 0.90))),
                manifest_value=fx.dex_manifest(margin=0.15),
            )
        )
        self.assertEqual(cell.outcome, "UNDECIDED")
        self.assertEqual(max(cell.ratios), 2.58)
        self.assertEqual(cell.looks[0].wins, 3)
        self.assertEqual(cell.looks[0].extremes, (0.9, 2.58))
        self.assertAlmostEqual(cell.looks[0].median, 0.94)

    def test_the_interval_is_the_t_interval_of_the_log_ratios(self):
        ratios = [1.02, 0.97, 1.05, 0.99]
        look = fx.cell_of(self.judged(fx.paired(fx.steady(ratios)))).looks[0]
        logs = [math.log(ratio) for ratio in ratios]
        half = statistics.stdev(logs) / 2
        for t, got in ((4.857, look.joint), (3.182, look.paired)):
            middle = statistics.fmean(logs)
            self.assertAlmostEqual(got[0], math.exp(middle - t * half))
            self.assertAlmostEqual(got[1], math.exp(middle + t * half))

    def test_engines_are_judged_apart(self):
        both = fx.dex_manifest()
        both["workloads"][0]["metrics"][0]["engines"] = ["gadgets", "jit"]
        runs = fx.paired(FAST) + fx.paired(fx.steady([1.3] * 4), engine="jit")
        report = self.judged(runs, manifest_value=both)
        self.assertEqual(fx.cell_of(report).outcome, "BETTER")
        self.assertEqual(fx.cell_of(report, engine="jit").outcome, "WORSE")


class LookTests(Fixture):
    # Undecided at four blocks and decided at eight: ratios around 1.0 whose
    # spread is too wide for the first look's t.
    SPREAD = (0.93, 1.07, 0.94, 1.06)

    def assert_bounds(self, got, logs, t):
        middle = statistics.fmean(logs)
        half = t * statistics.stdev(logs) / math.sqrt(len(logs))
        self.assertAlmostEqual(got[0], math.exp(middle - half), places=12)
        self.assertAlmostEqual(got[1], math.exp(middle + half), places=12)

    def test_the_bounds_at_each_look(self):
        ratios = (0.80, 1.25, 0.82, 1.22) * 5
        cell = fx.cell_of(self.judged(fx.paired(fx.steady(ratios))))
        logs = [math.log(ratio) for ratio in ratios]
        for look, joint, paired in zip(
            cell.looks, (4.857, 3.128, 2.625), (3.182, 2.365, 2.093), strict=True
        ):
            with self.subTest(blocks=look.blocks):
                self.assert_bounds(look.joint, logs[: look.blocks], joint)
                self.assert_bounds(look.paired, logs[: look.blocks], paired)

    def test_extension_to_eight_decides(self):
        first = fx.cell_of(self.judged(fx.paired(fx.steady(self.SPREAD))))
        self.assertEqual(first.outcome, "UNDECIDED")
        self.assertIn("extend to 8 blocks", first.notes)
        eight = fx.cell_of(self.judged(fx.paired(fx.steady(self.SPREAD * 2))))
        self.assertEqual([look.blocks for look in eight.looks], [4, 8])
        self.assertEqual([look.verdict for look in eight.looks], ["UNDECIDED", "LEVEL"])
        self.assertEqual(eight.outcome, "LEVEL")

    def test_twenty_blocks_and_the_budget(self):
        wide = (0.80, 1.25, 0.82, 1.22)
        cell = fx.cell_of(self.judged(fx.paired(fx.steady(wide * 5))))
        self.assertEqual([look.blocks for look in cell.looks], [4, 8, 20])
        self.assertEqual(cell.outcome, "UNDECIDED")
        self.assertTrue(any(note.startswith("budget reached") for note in cell.notes))

    def test_an_extension_that_was_not_completed_is_incomplete(self):
        runs = fx.paired(fx.steady(self.SPREAD + (1.0,)))
        cell = fx.cell_of(self.judged(runs))
        self.assertEqual(cell.outcome, "INCOMPLETE")
        self.assertIn("blocks past 4 do not complete the next look", cell.reasons)

    def test_the_first_decided_look_stands(self):
        ratios = (1.0, 1.0, 1.0, 1.0) + (1.5, 1.5, 1.5, 1.5)
        cell = fx.cell_of(self.judged(fx.paired(fx.steady(ratios))))
        self.assertEqual([look.verdict for look in cell.looks], ["LEVEL", "UNDECIDED"])
        self.assertEqual(cell.outcome, "LEVEL")

    def test_worse_at_a_later_look_holds(self):
        ratios = (1.0, 1.01, 1.0, 1.01) + (1.6, 1.61, 1.6, 1.61) * 4
        cell = fx.cell_of(self.judged(fx.paired(fx.steady(ratios))))
        self.assertEqual([look.verdict for look in cell.looks], ["LEVEL", "UNDECIDED", "WORSE"])
        self.assertEqual(cell.outcome, "WORSE")


class MissingEvidenceTests(Fixture):
    def test_too_few_blocks(self):
        cell = fx.cell_of(self.judged(fx.paired(FAST[:3])))
        self.assertEqual(cell.outcome, "INCOMPLETE")
        self.assertIn("3 complete blocks; the first look needs 4", cell.reasons)

    def test_a_missing_run_leaves_its_block_incomplete(self):
        runs = fx.paired(FAST)
        self.assertEqual(self.outcome(runs), "BETTER")
        self.assertEqual(self.outcome(runs[:-1]), "INCOMPLETE")

    def test_missing_values_are_missing_frames(self):
        runs = fx.paired(FAST)
        runs[5]["values"] = {}
        cell = fx.cell_of(self.judged(runs))
        self.assertEqual(cell.outcome, "INCOMPLETE")
        self.assertIn("not counted, arm A block 2 run 2: no value for this metric", cell.notes)

    def test_a_gap_in_the_blocks(self):
        runs = [run for run in fx.paired(FAST + FAST[:1]) if run["block"] != 3]
        cell = fx.cell_of(self.judged(runs))
        self.assertEqual(cell.outcome, "INCOMPLETE")
        self.assertIn("2 complete blocks; the first look needs 4", cell.reasons)

    def test_a_lost_validity_gate(self):
        for gate, state in (("scene", False), ("engine-entry", None)):
            with self.subTest(gate=gate):
                runs = fx.paired(FAST)
                if state is None:
                    del runs[0]["gates"][gate]
                else:
                    runs[0]["gates"][gate] = state
                cell = fx.cell_of(self.judged(runs))
                self.assertEqual(cell.outcome, "INCOMPLETE")
                self.assertTrue(any(f"gate {gate} not passed" in note for note in cell.notes))

    def test_a_workload_gate_counts(self):
        value = fx.dex_manifest()
        value["workloads"][0]["gates"] = ["hardware-decoder"]
        runs = fx.paired(FAST)
        runs[0]["gates"]["hardware-decoder"] = False
        self.assertEqual(self.outcome(runs, manifest_value=value), "INCOMPLETE")

    def test_health_gates(self):
        runs = fx.paired(FAST)
        runs[0]["gates"]["no-sigill"] = False
        cell = fx.cell_of(self.judged(runs))
        self.assertEqual(cell.outcome, "ALERT")
        self.assertIn("no-sigill failed (arm A block 1 run 1)", cell.alerts)
        runs = fx.paired(FAST)
        del runs[0]["gates"]["clean-shutdown"]
        self.assertEqual(self.outcome(runs), "INCOMPLETE")

    def test_a_voided_run_is_replaced(self):
        runs = fx.paired(FAST)
        replaced = copy.deepcopy(runs[0])
        replaced["void"] = "device warmed up before the window"
        replaced["values"] = {"dex64": 90.0}
        self.assertEqual(self.outcome([replaced, *runs]), "BETTER")
        with self.assertRaisesRegex(inputs.InputError, "recorded twice"):
            self.judged([runs[0], *runs])

    def test_zeros(self):
        runs = fx.paired(FAST)
        runs[-1]["values"]["dex64"] = 0
        cell = fx.cell_of(self.judged(runs))
        self.assertEqual(cell.outcome, "ALERT")
        self.assertIn("no progress: a value of zero (arm B block 4 run 2)", cell.alerts)
        self.assertIn("3 complete blocks; the first look needs 4", cell.reasons)
        with self.assertRaisesRegex(inputs.InputError, "non-negative"):
            self.judged(fx.paired([((-1.0, 1.0), (1.0, 1.0))]))

    def test_pending_payload(self):
        value = fx.manifest(
            fx.workload("dex2oat", 1, [fx.metric("dex64")], pending="not built yet")
        )
        cell = fx.cell_of(self.judged(fx.paired(FAST), manifest_value=value))
        self.assertEqual(cell.outcome, "INCOMPLETE")
        self.assertIn("payload pending: not built yet", cell.reasons)

    def test_provisional_margin(self):
        value = fx.dex_manifest(state="provisional")
        report = self.judged(fx.paired(FAST), manifest_value=value)
        cell = fx.cell_of(report)
        self.assertEqual(cell.outcome, "INCOMPLETE")
        self.assertIsNone(cell.decided)
        self.assertEqual(len(cell.looks), 1)
        self.assertNotIn("BETTER", judge.render(report))
        self.assertNotIn("extend to", judge.render(report))

    def test_a_stale_build(self):
        for runs, baseline_value, reason in (
            (
                fx.paired(FAST, built=(fx.build("e" * 40), None)),
                None,
                "arm A is not the published package: it differs in commit",
            ),
            (fx.paired(FAST, built=(None, fx.A_BUILD)), None, "arms A and B are the same build"),
            (
                fx.paired(FAST),
                fx.baseline(vcpus=2),
                "the baseline was measured under other conditions than these runs",
            ),
        ):
            with self.subTest(reason=reason):
                cell = fx.cell_of(self.judged(runs, baseline_value=baseline_value))
                self.assertEqual(cell.outcome, "INCOMPLETE")
                self.assertIn(reason, cell.reasons)
        runs = fx.paired(FAST)
        runs[-1]["build"] = fx.build("e" * 40, "f" * 40)
        self.assertIn("arm B holds 2 different builds", fx.cell_of(self.judged(runs)).reasons)


class PublishedPackageTests(Fixture):
    # B at 9 s against A at 10 s reads BETTER if A is taken for the published
    # package; against the published 7.5 s it is WORSE.
    SLOWER = [((10.0, 10.0), (9.0, 9.0))] * 4

    def test_arm_a_is_the_published_package(self):
        for label, built, field in (
            ("a Debug build", fx.build(configuration="Debug"), "configuration"),
            ("an automation build", fx.build(automationHarness=True), "flags"),
            ("another prefix", fx.build(prefix="2" * 64), "gpuPrefixes"),
            ("other artifacts", fx.build(artifacts=fx.NEW_ARTIFACTS), "artifacts"),
            ("another tree", fx.build(tree="e" * 40), "tree"),
        ):
            with self.subTest(label=label):
                runs = fx.paired(self.SLOWER, built=(built, None))
                cell = fx.cell_of(self.judged(runs))
                self.assertEqual(cell.outcome, "INCOMPLETE")
                self.assertIsNone(cell.decided)
                self.assertIn(
                    f"arm A is not the published package: it differs in {field}", cell.reasons
                )
        self.assertEqual(self.outcome(fx.paired(self.SLOWER)), "BETTER")

    def test_the_published_package_is_a_release(self):
        for published in (
            fx.build(configuration="Debug"),
            fx.build(automationHarness=True),
            fx.build(jitMeasurement=True),
            fx.build(unsignedProof=True),
        ):
            with self.assertRaisesRegex(inputs.InputError, "released package"):
                self.judged(fx.paired(FAST), baseline_value=fx.baseline(published=published))
        baseline = fx.baseline(published=fx.build(configuration="AltStore", noJit=True))
        self.assertEqual(self.outcome(fx.paired(FAST), baseline_value=baseline), "INCOMPLETE")

    def test_another_products_baseline(self):
        published = fx.build(
            artifacts={"deckarium-image": "20260101-image", "kernel-x86_64": "20260101-kernel"}
        )
        cell = fx.cell_of(
            self.judged(
                fx.paired(FAST),
                baseline_value=fx.baseline(published=published, product="deckarium"),
            )
        )
        self.assertIn("the baseline is of deckarium", cell.reasons)

    def test_a_build_record_holds_everything(self):
        def changed(edit):
            built = fx.build("b" * 40, "d" * 40, fx.NEW_ARTIFACTS)
            edit(built)
            return built

        for label, edit, message in (
            ("no prefixes", lambda b: b.pop("gpuPrefixes"), "missing gpuPrefixes"),
            ("no flags", lambda b: b.pop("flags"), "missing flags"),
            ("one flag less", lambda b: b["flags"].pop("noJit"), "missing noJit"),
            ("another flag", lambda b: b["flags"].update(x=True), "unknown x"),
            (
                "no kernel",
                lambda b: b["artifacts"].pop("kernel-android"),
                "missing kernel-android",
            ),
            ("no GPU", lambda b: b["gpuPrefixes"].clear(), "missing apple-gpu-ios-device"),
            (
                "a named artifact",
                lambda b: b["artifacts"].update({"android-release": "somebody-mac"}),
                "release ID",
            ),
            (
                "a named prefix",
                lambda b: b["gpuPrefixes"].update({"apple-gpu-ios-device": "mine"}),
                "SHA-256",
            ),
        ):
            with self.subTest(label=label):
                runs = fx.paired(FAST, built=(None, changed(edit)))
                with self.assertRaisesRegex(inputs.InputError, message):
                    self.judged(runs)


class ModelDecisionTests(Fixture):
    WORSE = (1.3, 1.31, 1.3, 1.31)

    def decision(self, blocks, reason="skew", metric="dex64", evidence="0" * 64):
        return {
            "workload": "dex2oat",
            "metric": metric,
            "engine": "gadgets",
            "blocks": blocks,
            "reason": reason,
            "evidence": evidence,
        }

    def made_on(self, runs, blocks, reason="skew", **arguments):
        """A decision about this look of these runs."""
        looks = fx.cell_of(self.judged(runs, **arguments)).looks
        (look,) = [look for look in looks if look.blocks == blocks]
        return self.decision(blocks, reason, evidence=look.evidence)

    def assert_refused(self, report, why, name="dex2oat/dex64"):
        cell = fx.cell_of(report, name)
        self.assertEqual(cell.refused, [why])
        self.assertEqual([look.invalid for look in cell.looks], [None] * len(cell.looks))
        self.assertTrue(report.held)
        self.assertIn(f"model decisions refused: {name} [gadgets]", judge.render(report))
        return cell

    def test_an_invalid_model_is_undecided_at_that_look(self):
        runs = fx.paired(fx.steady(self.WORSE))
        self.assertEqual(self.outcome(runs), "WORSE")
        report = self.judged(runs, decisions=[self.made_on(runs, 4)])
        cell = fx.cell_of(report)
        self.assertEqual(cell.outcome, "UNDECIDED")
        self.assertEqual(cell.looks[0].verdict, "UNDECIDED")
        self.assertIn("extend to 8 blocks", cell.notes)
        self.assertIn("no valid model: skew", judge.render(report))
        self.assertFalse(report.held)

    def test_the_next_look_decides(self):
        runs = fx.paired(fx.steady(self.WORSE * 2))
        cell = fx.cell_of(self.judged(runs, decisions=[self.made_on(runs, 4, "clustering")]))
        self.assertEqual([look.verdict for look in cell.looks], ["UNDECIDED", "WORSE"])
        self.assertEqual(cell.outcome, "WORSE")

    def test_alerts_and_missing_evidence_stay(self):
        runs = fx.paired(fx.steady(self.WORSE))
        runs[0]["gates"]["no-sigill"] = False
        self.assertEqual(self.outcome(runs, decisions=[self.made_on(runs, 4)]), "ALERT")
        runs = fx.paired(fx.steady(self.WORSE))
        decision = self.made_on(runs, 4)
        self.assertEqual(self.outcome(runs[:-1], decisions=[decision]), "INCOMPLETE")

    def test_no_bound_without_a_model_at_the_budget(self):
        wide = (0.80, 1.25, 0.82, 1.22)
        runs = fx.paired(fx.steady(wide * 5))
        decision = self.made_on(runs, 20, "dependent-events")
        cell = fx.cell_of(self.judged(runs, decisions=[decision]))
        self.assertIn("budget reached, without a valid model to bound a slowdown", cell.notes)

    def test_a_decision_holds_only_for_the_evidence_it_was_made_on(self):
        runs = fx.paired(fx.steady(self.WORSE))
        decision = self.made_on(runs, 4)

        def rebuilt(arm, built):
            changed = copy.deepcopy(runs)
            for run in changed:
                if run["arm"] == arm:
                    run["build"] = built
            return changed

        again = copy.deepcopy(runs)
        again[-1]["values"]["dex64"] += 0.001
        smaller = {"baseline_value": fx.baseline(vcpus=2), "vcpus": 2}
        for label, changed, header in (
            ("another candidate", rebuilt("B", fx.build("e" * 40, "f" * 40)), {}),
            ("another prefix", rebuilt("B", {**fx.B_BUILD, "gpuPrefixes": OTHER_PREFIX}), {}),
            ("another arm A", rebuilt("A", fx.build("e" * 40, "f" * 40)), {}),
            ("measured again", again, {}),
            ("other conditions", runs, smaller),
        ):
            with self.subTest(label=label):
                report = self.judged(changed, decisions=[decision], **header)
                cell = self.assert_refused(
                    report, "model decision for look 4: it names other evidence"
                )
                self.assertEqual(cell.looks[0].verdict, "WORSE")

    def test_a_decision_belongs_to_one_cell_and_one_look(self):
        two = fx.manifest(
            fx.workload("dex2oat", 1, [fx.metric("dex64"), fx.metric("dex32")]),
        )
        runs = fx.paired(fx.steady(self.WORSE * 2))
        for run in runs:
            run["values"]["dex32"] = run["values"]["dex64"]
        report = self.judged(runs, manifest_value=two)
        digest = fx.cell_of(report).looks[0].evidence
        for label, decision, name in (
            ("the other cell", self.decision(4, metric="dex32", evidence=digest), "dex32"),
            ("the other look", self.decision(8, evidence=digest), "dex64"),
        ):
            with self.subTest(label=label):
                report = self.judged(runs, manifest_value=two, decisions=[decision])
                cell = fx.cell_of(report, f"dex2oat/{name}")
                self.assertEqual(
                    cell.refused,
                    [f"model decision for look {decision['blocks']}: it names other evidence"],
                )
                self.assertTrue(report.held)

    def test_a_look_keeps_its_decision_when_blocks_are_added(self):
        runs = fx.paired(fx.steady(self.WORSE * 2))
        decision = self.made_on(runs[:16], 4)
        report = self.judged(list(reversed(runs)), decisions=[decision])
        cell = fx.cell_of(report)
        self.assertEqual([look.verdict for look in cell.looks], ["UNDECIDED", "WORSE"])
        self.assertEqual(cell.refused, [])
        replaced = copy.deepcopy(runs)
        replaced.append(copy.deepcopy(replaced[0]))
        replaced[0]["void"] = "fixture"
        replaced[-1]["values"]["dex64"] += 0.001
        self.assert_refused(
            self.judged(replaced, decisions=[decision]),
            "model decision for look 4: it names other evidence",
        )

    def test_a_decision_without_its_runs_does_nothing(self):
        decision = self.made_on(fx.paired(fx.steady(self.WORSE)), 4)
        report = self.judged([], decisions=[decision])
        cell = self.assert_refused(report, "model decision for look 4: the runs do not reach it")
        self.assertEqual(cell.outcome, "INCOMPLETE")
        two = fx.manifest(
            fx.workload("dex2oat", 1, [fx.metric("dex64"), fx.metric("dex32")]),
        )
        report = self.judged(
            fx.paired(FAST),
            manifest_value=two,
            decisions=[self.decision(4, metric="dex32")],
        )
        self.assert_refused(
            report, "model decision for look 4: the runs do not reach it", "dex2oat/dex32"
        )
        self.assertEqual(fx.cell_of(report).outcome, "BETTER")

    def test_decisions_are_checked(self):
        runs = fx.paired(FAST)
        self.assert_refused(
            self.judged(runs, decisions=[self.decision(8)]),
            "model decision for look 8: the runs do not reach it",
        )
        unbound = self.decision(4)
        del unbound["evidence"]
        for decisions, message in (
            ([self.decision(6)], "not a look"),
            ([self.decision(4, "bad luck")], "is not one of"),
            ([self.decision(4, metric="other")], "not a metric and engine"),
            ([self.decision(4), self.decision(4, "clustering")], "decided twice"),
            ([unbound], "missing evidence"),
            ([self.decision(4, evidence="abc")], "is not a SHA-256"),
        ):
            with self.subTest(message=message):
                with self.assertRaisesRegex(inputs.InputError, message):
                    self.judged(runs, decisions=decisions)
        with self.assertRaisesRegex(inputs.InputError, "no looks"):
            self.judged(
                [fx.record("dex2oat", "B", 1, 1, {"dex64": 8.0})],
                tier="screen",
                decisions=[self.decision(4)],
            )


class CalibrationTests(Fixture):
    def same_build(self, ratios):
        return fx.paired(fx.steady(ratios), built=(None, fx.A_BUILD))

    def test_calibration_allows_provisional_margins(self):
        value = fx.dex_manifest(state="provisional")
        cell = fx.cell_of(
            self.judged(
                self.same_build((1.0, 1.01, 0.99, 1.0)),
                manifest_value=value,
                calibration=True,
            )
        )
        self.assertEqual(cell.outcome, "LEVEL")
        self.assertLess(cell.scatter, cell.metric.margin)

    def test_scatter_at_the_margin_holds_the_run(self):
        ratios = (0.8, 1.25, 0.8, 1.25)
        report = self.judged(self.same_build(ratios), calibration=True)
        cell = fx.cell_of(report)
        self.assertGreaterEqual(cell.scatter, 0.12)
        self.assertAlmostEqual(cell.scatter, judge.scatter_of(cell.ratios))
        self.assertTrue(report.held)
        self.assertIn("scatter not below the margin: dex2oat/dex64", judge.render(report))

    def test_calibration_compares_one_build(self):
        with self.assertRaisesRegex(inputs.InputError, "one build"):
            self.judged(fx.paired(FAST), calibration=True)


AUDIO = fx.manifest(
    fx.workload(
        "video",
        1,
        [fx.metric("underruns", margin=1.0, rule="audio", floor={"alertAtLeast": 2})],
    )
)


class AudioTests(Fixture):
    def runs(self, a_events, b_events, seconds=30):
        blocks = [
            (
                tuple({"events": a_events, "activeSeconds": seconds} for _ in range(2)),
                tuple({"events": b_events, "activeSeconds": seconds} for _ in range(2)),
            )
        ] * 4
        return fx.paired(blocks, name="video", metric_id="underruns")

    def cell(self, *arguments, **keywords):
        report = self.judged(self.runs(*arguments, **keywords), manifest_value=AUDIO)
        return fx.cell_of(report, "video/underruns")

    def test_events_score_as_one_plus_the_rate(self):
        cell = self.cell(1, 0, seconds=30)
        self.assertEqual(cell.ratios, [0.5] * 4)
        self.assertEqual(cell.outcome, "BETTER")

    def test_more_events_are_worse(self):
        cell = self.cell(0, 4, seconds=60)
        self.assertEqual(cell.ratios, [3.0] * 4)
        self.assertEqual(cell.outcome, "WORSE")
        self.assertIn("2 reaches the floor of 2 (arm B block 1 run 1)", cell.alerts)

    def test_silence_in_both_arms_is_bounded_by_the_playback(self):
        cell = self.cell(0, 0, seconds=30)
        exposure = 8 * 30 / 30
        bound = 1 + math.log(120) / exposure
        self.assertAlmostEqual(cell.looks[0].joint[1], bound)
        self.assertAlmostEqual(cell.looks[0].joint[0], 1 / bound)
        self.assertEqual(cell.outcome, "LEVEL")
        short = self.cell(0, 0, seconds=5)
        self.assertEqual(short.outcome, "UNDECIDED")

    def test_one_event_in_either_arm_uses_the_blocks(self):
        runs = self.runs(0, 0)
        runs[-1]["values"]["underruns"]["events"] = 1
        self.assertEqual(sum(run["values"]["underruns"]["events"] for run in runs), 1)
        cell = fx.cell_of(self.judged(runs, manifest_value=AUDIO), "video/underruns")
        self.assertNotAlmostEqual(cell.looks[0].joint[1], 1 + math.log(120) / 8)

    def test_no_playback_is_no_progress(self):
        cell = self.cell(0, 0, seconds=0)
        self.assertEqual(cell.outcome, "ALERT")
        self.assertTrue(cell.alerts[0].startswith("no active playback"))


class FloorTests(Fixture):
    def test_a_floor_of_presents(self):
        value = fx.dex_manifest(direction="higher", floor={"alertBelow": 15})
        runs = fx.paired([((30.0, 30.0), (30.0, 14.9))] + [((30.0, 30.0), (30.0, 30.0))] * 3)
        cell = fx.cell_of(self.judged(runs, manifest_value=value))
        self.assertEqual(cell.outcome, "WORSE" if cell.looks[0].verdict == "WORSE" else "ALERT")
        self.assertIn("14.9 is below the floor of 15 (arm B block 1 run 2)", cell.alerts)

    def test_a_floor_of_twice_the_baseline_p95(self):
        value = fx.dex_manifest(floor={"alertAboveBaselineP95Times": 2})
        known = fx.baseline({"dex2oat/dex64/gadgets": {"median": 10, "p95": 11}})
        blocks = [((10.0, 10.0), (10.0, 10.0))] * 3 + [((10.0, 10.0), (10.0, 22.1))]
        cell = fx.cell_of(
            self.judged(fx.paired(blocks), manifest_value=value, baseline_value=known)
        )
        self.assertEqual(cell.outcome, "ALERT")
        self.assertEqual(len(cell.alerts), 1)
        cell = fx.cell_of(self.judged(fx.paired(FAST), manifest_value=value))
        self.assertEqual(cell.outcome, "INCOMPLETE")
        self.assertIn("the baseline has no p95 for this row's floor", cell.reasons)


WINDOWED = fx.manifest(
    fx.workload(
        "scene",
        1,
        [fx.metric("flushes", "higher", floor={"alertBelow": 4}, floorWindows=[3, 7])],
    )
)


def stretch(*counts, seconds=2.0):
    """A stretch of checkpoints with these flush counts."""
    return [{"seconds": seconds, "count": count} for count in counts]


# Twelve steady 2 s checkpoints: 3 flushes a second for 6 s, 7.5 overall.
DIP = (6, 6, 6) + (18,) * 9


class WindowTests(Fixture):
    def screened(self, *stretches, value=7.5):
        extra = {} if stretches == (None,) else {"windows": {"flushes": list(stretches)}}
        runs = [fx.record("scene", "B", 1, 1, {"flushes": value}, **extra)]
        report = self.judged(runs, manifest_value=WINDOWED, tier="screen")
        return fx.cell_of(report, "scene/flushes")

    def test_a_dip_alerts_although_the_value_does_not(self):
        cell = self.screened(stretch(*DIP))
        self.assertEqual(cell.outcome, "ALERT")
        self.assertIn("3 steady checkpoints run at 3/s", cell.alerts[0])
        self.assertEqual(self.screened(stretch(*(18,) * 12)).outcome, "NO-ALERT")

    def test_a_dip_in_a_pair_alerts_too(self):
        blocks = [((30.0, 30.0), (30.0, 30.0))] * 4
        runs = fx.paired(blocks, name="scene", metric_id="flushes")
        for run in runs:
            run["windows"] = {"flushes": [stretch(*(60,) * 7)]}
        report = self.judged(runs, manifest_value=WINDOWED)
        self.assertEqual(fx.cell_of(report, "scene/flushes").outcome, "LEVEL")
        runs[-1]["windows"] = {"flushes": [stretch(60, 60, 4, 4, 4, 60, 60)]}
        report = self.judged(runs, manifest_value=WINDOWED)
        self.assertEqual(fx.cell_of(report, "scene/flushes").outcome, "ALERT")

    def test_checkpoints_are_consecutive_within_a_stretch(self):
        # The two low ones end one stretch and the third begins the next.
        cell = self.screened(stretch(18, 6, 6), stretch(6, 18, 18))
        self.assertEqual(cell.outcome, "NO-ALERT")

    def test_missing_window_evidence_is_incomplete(self):
        for stretches, reason in (
            ((None,), "no window evidence for this metric"),
            ((), "no window evidence for this metric"),
            ((stretch(18, 18),), "a window stretch of fewer than 3 checkpoints"),
            ((stretch(18, 18, 18), stretch(18)), "a window stretch of fewer than 3 checkpoints"),
        ):
            with self.subTest(stretches=stretches):
                cell = self.screened(*stretches)
                self.assertEqual(cell.outcome, "INCOMPLETE")
                self.assertTrue(any(reason in note for note in cell.notes), cell.notes)

    def test_windows_belong_to_metrics_that_have_them(self):
        with self.assertRaisesRegex(inputs.InputError, "takes no windows"):
            self.judged(
                [fx.record("dex2oat", "B", 1, 1, {"dex64": 1.0}, windows={"dex64": []})],
                tier="screen",
            )
        for changed, message in (
            ({"floorWindows": [3, 7]}, "need an alertBelow floor"),
            ({"floorWindows": [7, 3], "floor": {"alertBelow": 4}}, "not an integer"),
        ):
            with self.subTest(message=message):
                with self.assertRaisesRegex(inputs.InputError, message):
                    self.judged([], manifest_value=fx.dex_manifest(**changed))


SCREEN = fx.manifest(
    fx.workload(
        "dex2oat",
        1,
        [
            fx.metric("dex64", floor={"alertAboveBaselineP95Times": 2}),
            fx.metric("dex32", screen="none"),
        ],
    ),
    fx.workload("video", 2, [fx.metric("presents", "higher", floor={"alertBelow": 15})]),
    fx.workload("idle", 3, [fx.metric("wakeups", screen="optional")]),
    screens={"standard": {}, "scheduler": {"idle": 2}},
)
SCREEN_BASELINE = fx.baseline({"dex2oat/dex64/gadgets": {"median": 10, "p95": 11}})


class ScreenTests(Fixture):
    def screened(self, runs, profile="standard"):
        return self.judged(
            runs,
            manifest_value=SCREEN,
            baseline_value=SCREEN_BASELINE,
            tier="screen",
            profile=profile,
        )

    def idle(self, run, **extra):
        return fx.record("idle", "B", 1, run, {"wakeups": 5.0}, **extra)

    def test_a_profile_names_its_repetitions(self):
        def cell(*idle, profile="scheduler"):
            report = self.screened(self.runs() + list(idle), profile)
            found = [c for c in report.cells if c.name == "idle/wakeups [gadgets]"]
            return found[0] if found else None

        self.assertEqual(cell(self.idle(1), self.idle(2)).outcome, "NO-ALERT")
        lost = self.idle(2, gates={"no-stall": True})
        for idle in ((self.idle(1),), (self.idle(1), lost)):
            with self.subTest(records=len(idle)):
                short = cell(*idle)
                self.assertEqual(short.outcome, "INCOMPLETE")
                self.assertIn("1 of 2 required values count", short.reasons)
        self.assertEqual(cell().outcome, "INCOMPLETE")
        self.assertIsNone(cell(profile="standard"))
        self.assertEqual(cell(self.idle(1), profile="standard").outcome, "NO-ALERT")

    def test_repetitions_are_counted_per_engine(self):
        value = copy.deepcopy(SCREEN)
        value["workloads"][2]["metrics"][0]["engines"] = ["gadgets", "jit"]
        runs = self.runs() + [self.idle(1), self.idle(2), self.idle(1, engine="jit")]
        report = self.judged(
            runs,
            manifest_value=value,
            baseline_value=SCREEN_BASELINE,
            tier="screen",
            profile="scheduler",
        )
        self.assertEqual(fx.cell_of(report, "idle/wakeups").outcome, "NO-ALERT")
        self.assertEqual(fx.cell_of(report, "idle/wakeups", "jit").outcome, "INCOMPLETE")

    def test_a_screen_names_a_profile_of_the_manifest(self):
        with self.assertRaisesRegex(inputs.InputError, "is not one of"):
            self.screened(self.runs(), "other")
        full = fx.results(fx.paired(FAST), profile="standard")
        loaded = inputs.load_manifest(fx.write(self.directory, "manifest.json", fx.dex_manifest()))
        with self.assertRaisesRegex(inputs.InputError, "only a screen"):
            inputs.load_results([fx.write(self.directory, "full.json", full)], loaded)
        for screens, message in (
            ({"standard": {"other": 1}}, "not a screened workload"),
            ({"standard": {"idle": 3}}, "not an integer"),
        ):
            with self.subTest(message=message):
                value = {**SCREEN, "screenProfiles": screens}
                with self.assertRaisesRegex(inputs.InputError, message):
                    inputs.load_manifest(fx.write(self.directory, "bad.json", value))

    def runs(self, dex=10.0, presents=30.0):
        return [
            fx.record("dex2oat", "B", 1, 1, {"dex64": dex}),
            fx.record("video", "B", 1, 1, {"presents": presents}),
        ]

    def test_a_clean_screen_gives_no_verdicts(self):
        report = self.screened(self.runs())
        self.assertEqual(
            {cell.name: cell.outcome for cell in report.cells},
            {"dex2oat/dex64 [gadgets]": "NO-ALERT", "video/presents [gadgets]": "NO-ALERT"},
        )
        self.assertFalse(report.held)
        self.assertNotRegex(judge.render(report), r"BETTER|WORSE|LEVEL|UNDECIDED|look ")

    def test_floors_alert(self):
        report = self.screened(self.runs(dex=22.1, presents=14))
        self.assertEqual([cell.outcome for cell in report.cells], ["ALERT", "ALERT"])
        self.assertTrue(report.held)

    def test_a_missing_required_row_is_incomplete(self):
        report = self.screened(self.runs()[:1])
        self.assertEqual(fx.cell_of(report, "video/presents").outcome, "INCOMPLETE")
        self.assertIn("no run counts", fx.cell_of(report, "video/presents").reasons)

    def test_the_screen_measures_the_candidate_alone(self):
        with self.assertRaisesRegex(inputs.InputError, "arm B"):
            self.screened([fx.record("dex2oat", "A", 1, 1, {"dex64": 10.0})])


class ReportTests(Fixture):
    def test_rollup_names_worse_first(self):
        value = fx.manifest(
            fx.workload("dex2oat", 1, [fx.metric("dex64"), fx.metric("dex32")]),
            fx.workload("video", 2, [fx.metric("presents", "higher", margin=0.08)]),
        )
        runs = fx.paired(FAST) + fx.paired(FAST, metric_id="dex32")
        runs += fx.paired([((30.0, 30.0), (20.0, 20.0))] * 4, name="video", metric_id="presents")
        # The two dex metrics share a record per run: merge them.
        merged = {}
        for run in runs:
            key = (run["workload"], run["arm"], run["block"], run["run"])
            merged.setdefault(key, run)["values"].update(run["values"])
        text = judge.render(self.judged(list(merged.values()), manifest_value=value))
        self.assertIn(
            "MIXED: better dex2oat/dex64 [gadgets], dex2oat/dex32 [gadgets];"
            " worse video/presents [gadgets]",
            text,
        )
        self.assertIn("roll-up: WORSE 1, BETTER 2", text)
        self.assertLess(text.index("WORSE      video"), text.index("BETTER     dex2oat/dex64"))
        self.assertIn("block ratios: 1.500 1.500 1.500 1.500", text)
        self.assertIn("look 4: joint 95 % [", text)

    def test_exit_status(self):
        clean = self.run_tool(fx.paired(FAST))
        self.assertEqual(clean.returncode, 0, clean.stderr)
        self.assertIn("BETTER", clean.stdout)
        worse = self.run_tool(fx.paired(fx.steady([1.3] * 4)))
        self.assertEqual(worse.returncode, 1, worse.stderr)
        short = self.run_tool(fx.paired(FAST[:2]))
        self.assertEqual(short.returncode, 1, short.stderr)
        bad = self.run_tool(fx.paired(FAST), header={"tier": "nightly"})
        self.assertEqual(bad.returncode, 2, bad.stdout)
        self.assertIn("qualify_judge:", bad.stderr)


class InputTests(Fixture):
    def manifest(self, value):
        return inputs.load_manifest(fx.write(self.directory, "manifest.json", value))

    def test_manifest_refusals(self):
        def changed(edit):
            value = fx.dex_manifest()
            edit(value["workloads"][0])
            return value

        placeholder = {"name": "page", "version": "1", "sha256": "0" * 64}
        for label, value, message in (
            ("unknown field", changed(lambda w: w.update(note="x")), "unknown note"),
            (
                "placeholder digest",
                changed(lambda w: w.update(payloads=[placeholder])),
                "placeholder is not a digest",
            ),
            (
                "placeholder version",
                changed(
                    lambda w: w.update(
                        payloads=[{**placeholder, "version": "TBD", "sha256": "ab" * 32}]
                    )
                ),
                "placeholder is not a version",
            ),
            ("no payload", changed(lambda w: w.pop("payloads")), "no payload"),
            (
                "not finite",
                changed(lambda w: w["metrics"][0].update(margin=float("nan"))),
                "not a finite number",
            ),
            (
                "two floors",
                changed(
                    lambda w: w["metrics"][0].update(floor={"alertBelow": 1, "alertAtLeast": 2})
                ),
                "exactly one",
            ),
        ):
            with self.subTest(label=label):
                with self.assertRaisesRegex(inputs.InputError, message):
                    self.manifest(value)
        with self.assertRaisesRegex(inputs.InputError, "repeats the key"):
            path = fx.write(self.directory, "twice.json", '{"schema": 1, "schema": 1}')
            inputs.load_manifest(path)

    def test_conditions_are_controlled_names(self):
        # Assembled here: the shapes are what the repository keeps out.
        device = "-".join(("0f1e2d3c", "4b5a69780000000a"))
        address = ".".join(("10", "0", "0", "1"))
        loaded = self.manifest(fx.dex_manifest())
        for field, name in (
            ("deviceClass", device),
            ("deviceClass", "somebody's phone"),
            ("deviceClass", "a" * 40),
            ("display", "somebody-mac"),
            ("protocol", address),
            ("os", address),
            ("os", "27.2 on somebody-mac"),
        ):
            with self.subTest(field=field, name=name):
                path = fx.write(self.directory, "baseline.json", fx.baseline(**{field: name}))
                with self.assertRaisesRegex(inputs.InputError, "is not"):
                    inputs.load_baseline(path, loaded)
                record = fx.results(fx.paired(FAST), **{field: name})
                with self.assertRaisesRegex(inputs.InputError, "is not"):
                    inputs.load_results([fx.write(self.directory, "r.json", record)], loaded)

    def test_results_files_agree(self):
        loaded = self.manifest(fx.dex_manifest())
        one = fx.write(self.directory, "one.json", fx.results(fx.paired(FAST[:2])))
        other = fx.write(self.directory, "two.json", fx.results([], vcpus=2))
        with self.assertRaisesRegex(inputs.InputError, "differ from the first file"):
            inputs.load_results([one, other], loaded)

    def test_the_tracked_manifest_loads(self):
        tracked = inputs.load_manifest(inputs.ROOT / inputs.MANIFEST_PATH)
        rows = {metric.workload for metric in tracked.metrics}
        self.assertEqual(len(rows), 16)
        self.assertEqual({metric.product for metric in tracked.metrics}, set(inputs.PRODUCTS))
        # Nothing is frozen before an A against A calibration.
        self.assertEqual({metric.state for metric in tracked.metrics}, {"provisional"})
        self.assertEqual(
            {
                f"{metric.workload}/{metric.id}": metric.floor_windows
                for metric in tracked.metrics
                if metric.floor_windows
            },
            {
                "aquarium/scanout-flushes": (3, 7),
                "scene-vulkan/flushes": (3, 7),
                "scene-gles/flushes": (3, 7),
            },
        )
        self.assertEqual(tracked.screen_profiles["scheduler-power"], {"idle-wakeups": 2})


class HistoricalTests(Fixture):
    """The three replays the design reports, from the runs' seconds."""

    DEX32 = (
        ((12.63, 14.63), (9.88, 7.13)),
        ((14.59, 13.78), (7.06, 7.22)),
        ((13.78, 14.93), (7.03, 7.25)),
        ((14.86, 14.04), (7.26, 6.96)),
    )
    DEX64 = (
        ((4.07, 4.30), (4.39, 4.13)),
        ((4.42, 4.08), (4.23, 4.36)),
        ((4.17, 4.33), (4.01, 4.35)),
        ((4.32, 4.16), (4.20, 4.01)),
    )

    def replay(self, blocks, margin):
        report = self.judged(fx.paired(blocks), manifest_value=fx.dex_manifest(margin=margin))
        return fx.cell_of(report)

    def assert_interval(self, cell, low, high, places):
        self.assertAlmostEqual(cell.looks[0].joint[0], low, places=places)
        self.assertAlmostEqual(cell.looks[0].joint[1], high, places=places)

    def test_jit_dex32_is_better(self):
        cell = self.replay(self.DEX32, 0.12)
        self.assertEqual([round(r, 3) for r in cell.ratios], [0.624, 0.503, 0.497, 0.492])
        self.assert_interval(cell, 0.400, 0.694, 3)
        self.assertEqual(cell.outcome, "BETTER")

    def test_jit_dex64_is_level(self):
        cell = self.replay(self.DEX64, 0.12)
        self.assert_interval(cell, 0.940, 1.053, 3)
        self.assertEqual(cell.outcome, "LEVEL")

    def test_gadgets_gallery_stays_undecided(self):
        cell = self.replay(fx.steady((2.58, 0.94, 0.94, 0.90), level=0.40), 0.15)
        self.assert_interval(cell, 0.345, 4.155, 3)
        self.assertEqual(cell.outcome, "UNDECIDED")


if __name__ == "__main__":
    unittest.main()
