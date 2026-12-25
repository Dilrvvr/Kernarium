#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The release receipt: what it binds, and what makes it stop clearing a commit."""

from __future__ import annotations

import contextlib
import io
import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import qualification_fixtures as fx
from qualification_fixtures import inputs, judge

TOOL = fx.PERF / "qualify_judge.py"
FAST = [((10.0, 10.0), (8.0, 8.0))] * 4
AOT = "f" * 64
DESCRIPTORS = {
    "android-release": "LINEAGE24_ACCEPTED_RELEASE_ID='20260102-new'\n",
    "android-aot": (
        f"LINEAGE24_ACCEPTED_AOT_ARTIFACT_SHA256='{AOT}'\nLINEAGE24_ACCEPTED_AOT_ARCHIVES='yes'\n"
    ),
    "kernel-android": "UML_KERNEL_ARTIFACT_RELEASE_ID='20260101-kernel'\n",
}
ARTIFACTS = {**fx.NEW_ARTIFACTS, "android-aot": AOT}


def git(repository: Path, *arguments: str) -> str:
    return subprocess.run(
        ["git", "-C", str(repository), *arguments],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=30,
    ).stdout.strip()


def commit(repository: Path, message: str) -> tuple[str, str]:
    """Commit everything; the new commit and its tree."""
    git(repository, "add", "-A")
    git(repository, "commit", "-q", "-m", message)
    commit_id, tree = git(repository, "rev-parse", "HEAD", "HEAD^{tree}").split()
    return commit_id, tree


# Every test runs under one CTest limit, so the fixture starts as few
# processes as it can: one repository made once and copied, and the tool's
# command line run in this process.
class Fixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temporary.cleanup)
        cls.template = Path(temporary.name).resolve() / "tree"
        cls.template.mkdir()
        fx.write(cls.template, inputs.MANIFEST_PATH, fx.dex_manifest())
        for name, text in DESCRIPTORS.items():
            fx.write(cls.template, judge.DESCRIPTORS["andarium"][name][0], text)
        git(cls.template, "init", "-q", ".")
        cls.template_head = commit(cls.template, "fixture")

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.scratch = Path(temporary.name).resolve()
        self.repository = self.scratch / "tree"
        shutil.copytree(self.template, self.repository)
        self.commit_id, self.tree_id = self.template_head
        self.receipt = self.scratch / "receipt.json"
        self.baseline = fx.write(self.scratch, "baseline.json", fx.baseline())

    def commit(self, message):
        self.commit_id, self.tree_id = commit(self.repository, message)

    def candidate(
        self, artifacts=None, configuration="Release", commit_id=None, tree=None, **other
    ):
        return fx.build(
            commit_id or self.commit_id,
            tree or self.tree_id,
            ARTIFACTS if artifacts is None else artifacts,
            configuration,
            **other,
        )

    def results(self, blocks=None, built=None, **header):
        runs = fx.paired(blocks or FAST, built=(None, built or self.candidate()))
        return fx.write(self.scratch, "results.json", fx.results(runs, **header))

    def command_line(self, command, *arguments):
        return [command, "--repository", str(self.repository), *map(str, arguments)]

    def tool(self, command, *arguments):
        argv = self.command_line(command, *arguments)
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            try:
                status = judge.main(argv)
            except SystemExit as stopped:  # argparse refuses the command line
                status = stopped.code
        return subprocess.CompletedProcess(argv, status, stdout.getvalue(), stderr.getvalue())

    def process(self, command, *arguments):
        return subprocess.run(
            [sys.executable, "-B", str(TOOL), *self.command_line(command, *arguments)],
            capture_output=True,
            text=True,
            check=False,
            stdin=subprocess.DEVNULL,
            timeout=60,
        )

    def write_receipt(self, *results, output=None):
        return self.tool(
            "receipt",
            "--baseline",
            self.baseline,
            "--output",
            output or self.receipt,
            *(results or [self.results()]),
        )

    def verify(self, product="andarium", baseline=None, archive=None, built=None):
        """verify-receipt against the archive step's record of the build."""
        record = fx.archive(built or self.candidate(), product)
        return self.tool(
            "verify-receipt",
            "--receipt",
            self.receipt,
            "--product",
            product,
            "--baseline",
            baseline or self.baseline,
            "--archive-build",
            archive or fx.write(self.scratch, "archive.json", record),
        )

    def assert_refused(self, run, reason):
        self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
        self.assertIn(reason, run.stdout)

    def assert_clears(self, run):
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("clears this commit's archive", run.stdout)

    def edit_receipt(self, edit):
        value = json.loads(self.receipt.read_text())
        edit(value)
        self.receipt.write_text(json.dumps(value))


class ReceiptTests(Fixture):
    def test_a_receipt_binds_the_commit_and_verifies(self):
        written = self.write_receipt()
        self.assertEqual(written.returncode, 0, written.stdout + written.stderr)
        receipt = json.loads(self.receipt.read_text())
        self.assertEqual(receipt["status"], "clear")
        self.assertEqual(receipt["commit"], self.commit_id)
        self.assertEqual(receipt["tree"], self.tree_id)
        self.assertEqual(receipt["artifacts"], ARTIFACTS)
        self.assertEqual(receipt["measuredBuild"], self.candidate())
        self.assertEqual(receipt["baselineKey"], fx.baseline()["key"])
        (row,) = receipt["verdicts"]
        low, high = row.pop("interval")
        self.assertAlmostEqual(low, 0.8)
        self.assertAlmostEqual(high, 0.8)
        self.assertEqual(
            row,
            {
                "workload": "dex2oat",
                "metric": "dex64",
                "engine": "gadgets",
                "outcome": "BETTER",
                "blocks": 4,
                "excessMiB": None,
                "modelInvalid": None,
            },
        )
        self.assertNotIn(str(self.scratch), self.receipt.read_text())
        self.assert_clears(self.verify())

    def test_the_command_exits_with_the_answer(self):
        written = self.process(
            "receipt", "--baseline", self.baseline, "--output", self.receipt, self.results()
        )
        self.assertEqual(written.returncode, 0, written.stdout + written.stderr)
        self.assertIn("receipt: clear", written.stdout)
        fx.write(self.repository, "untracked.txt", "x")
        unclean = self.process(
            "receipt", "--baseline", self.baseline, "--output", self.receipt, self.results()
        )
        self.assert_refused(unclean, "not clean")
        unbound = self.process("verify-receipt", "--receipt", self.receipt)
        self.assertEqual(unbound.returncode, 2, unbound.stdout)

    def test_a_dirty_tree_is_refused(self):
        fx.write(self.repository, "untracked.txt", "x")
        self.assert_refused(self.write_receipt(), "not clean")
        self.assertFalse(self.receipt.exists())

    def test_a_stale_build_is_refused(self):
        for built, reason in (
            (
                self.candidate(artifacts={**ARTIFACTS, "android-release": "20260101-old"}),
                "android-release",
            ),
            (self.candidate(artifacts=fx.NEW_ARTIFACTS), "android-aot"),
            (self.candidate(commit_id="b" * 40), "stale build"),
            (self.candidate(tree="d" * 40), "stale build"),
            (self.candidate(configuration="Debug"), "not Release"),
            (self.candidate(automationHarness=True), "built with automationHarness"),
            (self.candidate(unsignedProof=True), "built with unsignedProof"),
        ):
            with self.subTest(reason=reason):
                self.assert_refused(self.write_receipt(self.results(built=built)), reason)
                self.assertFalse(self.receipt.exists())

    def test_the_aot_artifact_counts_where_archives_carry_it(self):
        relative = judge.DESCRIPTORS["andarium"]["android-aot"][0]
        fx.write(
            self.repository,
            relative,
            DESCRIPTORS["android-aot"].replace("'yes'", "'no'"),
        )
        self.commit("archives leave the AOT component out")
        self.assert_refused(self.write_receipt(), "android-aot")
        built = self.candidate(artifacts=fx.NEW_ARTIFACTS)
        written = self.write_receipt(self.results(built=built))
        self.assertEqual(written.returncode, 0, written.stdout + written.stderr)
        self.assert_clears(self.verify(built=built))

    def test_a_screen_gives_no_receipt(self):
        results = fx.write(
            self.scratch,
            "screen.json",
            fx.results(
                [fx.record("dex2oat", "B", 1, 1, {"dex64": 8.0}, built=self.candidate())],
                tier="screen",
            ),
        )
        self.assert_refused(self.write_receipt(results), "screen")

    def test_a_receipt_stays_outside_the_tree(self):
        written = self.write_receipt(output=self.repository / "receipt.json")
        self.assert_refused(written, "outside the work tree")

    def test_a_held_run_writes_a_held_receipt_that_does_not_clear(self):
        written = self.write_receipt(self.results(fx.steady([1.3] * 4)))
        self.assertEqual(written.returncode, 1, written.stdout + written.stderr)
        self.assertIn("receipt: held", written.stdout)
        self.assert_refused(self.verify(), "is WORSE")

    def test_another_commit_is_not_cleared(self):
        self.assertEqual(self.write_receipt().returncode, 0)
        built = self.candidate()
        fx.write(
            self.repository,
            judge.DESCRIPTORS["andarium"]["android-release"][0],
            "LINEAGE24_ACCEPTED_RELEASE_ID='20260103-newer'\n",
        )
        self.assert_refused(self.verify(built=built), "not clean")
        self.commit("a newer image")
        refused = self.verify(built=built)
        self.assert_refused(refused, "another commit")
        self.assertIn("accepted artifacts differ", refused.stdout)

    def test_the_archive_must_be_the_measured_build(self):
        self.assertEqual(self.write_receipt().returncode, 0)
        for built, field in (
            (self.candidate(prefix="2" * 64), "gpuPrefixes"),
            (self.candidate(noJit=True), "flags"),
            (self.candidate(configuration="AltStore"), "configuration"),
            (self.candidate(artifacts=fx.NEW_ARTIFACTS), "artifacts"),
        ):
            with self.subTest(field=field):
                refused = self.verify(built=built)
                self.assert_refused(
                    refused, f"the archive differs from the measured build in {field}"
                )
        self.assert_clears(self.verify())

    def test_an_archive_without_provenance_is_refused(self):
        self.assertEqual(self.write_receipt().returncode, 0)
        for field in inputs.BUILD_KEYS:
            with self.subTest(field=field):
                record = fx.archive(self.candidate())
                del record["build"][field]
                path = fx.write(self.scratch, "bad.json", record)
                refused = self.verify(archive=path)
                self.assertEqual(refused.returncode, 2, refused.stdout + refused.stderr)
                self.assertIn(f"missing {field}", refused.stderr)

    def test_a_replaced_baseline_does_not_clear(self):
        self.assertEqual(self.write_receipt().returncode, 0)
        self.assert_clears(self.verify())
        for label, value in (
            ("another package", fx.baseline(commit="e" * 40)),
            (
                "the same package, measured again",
                fx.baseline({"dex2oat/dex64/gadgets": {"median": 9}}),
            ),
            ("other conditions", fx.baseline(vcpus=2)),
        ):
            with self.subTest(label=label):
                other = fx.write(self.scratch, "other.json", value)
                self.assert_refused(
                    self.verify(baseline=other), "published baseline differs from the receipt's"
                )
        unbound = self.tool("verify-receipt", "--receipt", self.receipt, "--product", "andarium")
        self.assertEqual(unbound.returncode, 2, unbound.stdout)
        self.assertIn("--baseline", unbound.stderr)

    def test_an_earlier_candidates_model_decision_does_not_clear_the_next(self):
        blocks = [((20.0, 20.0), (b, b)) for b in (25.0, 24.0, 26.0, 25.0)]
        results = self.results(blocks)
        first = self.write_receipt(results)
        self.assert_refused(first, "WORSE")
        decision = {
            "workload": "dex2oat",
            "metric": "dex64",
            "engine": "gadgets",
            "blocks": 4,
            "reason": "clustering",
        }
        # A report that prints no digest gives none to copy.
        for digest in re.findall(r"look 4 evidence ([0-9a-f]{64})", first.stdout):
            decision["evidence"] = digest
        alone = fx.write(self.scratch, "decision.json", fx.results([], decisions=[decision]))
        written = self.write_receipt(results, alone)
        self.assertEqual(written.returncode, 0, written.stdout + written.stderr)
        self.assert_clears(self.verify())

        fx.write(self.repository, "change.txt", "the next candidate\n")
        self.commit("the next candidate")
        held = self.write_receipt(self.results(blocks), alone)
        self.assertEqual(held.returncode, 1, held.stdout + held.stderr)
        self.assertIn("model decision for look 4: it names other evidence", held.stdout)
        self.assertIn("receipt: held", held.stdout)
        self.assert_refused(self.verify(), "is WORSE")

    def test_the_product_is_bound(self):
        self.assertEqual(self.write_receipt().returncode, 0)
        artifacts = {"deckarium-image": "20260101-image", "kernel-x86_64": "20260101-kernel"}
        built = self.candidate(artifacts=artifacts)
        self.assert_refused(self.verify("deckarium", built=built), "not deckarium")

    def test_only_controlled_names_reach_a_receipt(self):
        refused = self.write_receipt(self.results(deviceClass="somebody-mac"))
        self.assertEqual(refused.returncode, 2, refused.stdout + refused.stderr)
        self.assertFalse(self.receipt.exists())


class ReceiptContentTests(Fixture):
    """verify-receipt judges what the receipt says, not only what it names."""

    def test_the_rows_are_the_manifests_cells_once_each(self):
        self.assertEqual(self.write_receipt().returncode, 0)

        def worse_first(receipt):
            receipt["verdicts"].insert(0, {**receipt["verdicts"][0], "outcome": "WORSE"})

        self.edit_receipt(worse_first)
        self.assert_refused(self.verify(), "appears twice")
        self.edit_receipt(lambda receipt: receipt.update(verdicts=[]))
        self.assert_refused(self.verify(), "is absent")
        self.assertEqual(self.write_receipt().returncode, 0)

        def another(receipt):
            receipt["verdicts"].append({**receipt["verdicts"][0], "metric": "other"})

        self.edit_receipt(another)
        self.assert_refused(self.verify(), "is not a cell of andarium")

    def test_a_clear_row_has_a_look_and_an_interval_that_give_it(self):
        for label, change, reason in (
            ("no look", {"blocks": 0, "interval": None}, "without a completed look"),
            ("a short interval", {"interval": None}, "without a completed look"),
            ("worse bounds", {"interval": [1.5, 1.6]}, "the interval does not give BETTER"),
            ("level bounds", {"interval": [0.99, 1.01]}, "the interval does not give BETTER"),
            ("another outcome", {"outcome": "LEVEL"}, "the interval does not give LEVEL"),
            ("no model", {"modelInvalid": "skew"}, "from a look with no valid model"),
            ("a screen row", {"outcome": "NO-ALERT"}, "is NO-ALERT"),
        ):
            with self.subTest(label=label):
                self.assertEqual(self.write_receipt().returncode, 0)
                self.edit_receipt(lambda r, c=change: r["verdicts"][0].update(c))
                self.assert_refused(self.verify(), reason)

    def test_the_candidate_carries_the_accepted_artifacts(self):
        self.assertEqual(self.write_receipt().returncode, 0)

        def older(receipt):
            receipt["measuredBuild"]["artifacts"]["android-release"] = "20260101-old"

        self.edit_receipt(older)
        stale = self.candidate(artifacts={**ARTIFACTS, "android-release": "20260101-old"})
        self.assert_refused(self.verify(built=stale), "does not carry the accepted android-release")

    def test_a_malformed_receipt_is_refused_input(self):
        for label, edit in (
            ("an extra field", lambda r: r.update(extra=1)),
            ("a status", lambda r: r.update(status="clearer")),
            ("a digest", lambda r: r.update(manifestSha256="abc")),
            ("a result digest", lambda r: r.update(resultsSha256=["x"])),
            ("no results", lambda r: r.update(resultsSha256=[])),
            ("an interval", lambda r: r["verdicts"][0].update(interval=[2, 1])),
            ("a block count", lambda r: r["verdicts"][0].update(blocks=7)),
            ("a name", lambda r: r["baselineKey"].update(deviceClass="somebody-mac")),
            ("a number as text", lambda r: r["verdicts"][0].update(interval=["1", "2"])),
        ):
            with self.subTest(label=label):
                self.assertEqual(self.write_receipt().returncode, 0)
                self.edit_receipt(edit)
                refused = self.verify()
                self.assertEqual(refused.returncode, 2, refused.stdout + refused.stderr)

    def test_a_provisional_manifest_never_clears(self):
        fx.write(self.repository, inputs.MANIFEST_PATH, fx.dex_manifest(state="provisional"))
        self.commit("provisional margins")
        self.assertEqual(self.write_receipt().returncode, 1)

        def pretend(receipt):
            receipt["status"] = "clear"
            receipt["verdicts"][0].update(outcome="BETTER", blocks=4, interval=[0.8, 0.8])

        self.edit_receipt(pretend)
        self.assert_refused(self.verify(), "provisional margins or pending payloads")


if __name__ == "__main__":
    unittest.main()
