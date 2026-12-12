#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The release receipt: what it binds, and what makes it stop clearing a commit."""

from __future__ import annotations

import json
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
    "android-release": "LINEAGE24_ACCEPTED_RELEASE_ID='new'\n",
    "android-aot": f"LINEAGE24_ACCEPTED_AOT_ARTIFACT_SHA256='{AOT}'\n",
    "kernel-android": "UML_KERNEL_ARTIFACT_RELEASE_ID='kernel-1'\n",
}
ARTIFACTS = {"android-release": "new", "android-aot": AOT, "kernel-android": "kernel-1"}


def git(repository: Path, *arguments: str) -> str:
    return subprocess.run(
        ["git", "-C", str(repository), *arguments],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=30,
    ).stdout.strip()


def commit(repository: Path, message: str) -> None:
    git(repository, "add", "-A")
    git(repository, "commit", "-q", "-m", message)


class Fixture(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.scratch = Path(temporary.name).resolve()
        self.repository = self.scratch / "tree"
        self.repository.mkdir()
        fx.write(self.repository, inputs.MANIFEST_PATH, fx.dex_manifest())
        for name, text in DESCRIPTORS.items():
            fx.write(self.repository, judge.DESCRIPTORS["andarium"][name][0], text)
        git(self.repository, "init", "-q", ".")
        commit(self.repository, "fixture")
        self.receipt = self.scratch / "receipt.json"
        self.baseline = fx.write(self.scratch, "baseline.json", fx.baseline())

    def candidate(self, artifacts=None, configuration="Release", commit_id=None, tree=None):
        return fx.build(
            commit_id or git(self.repository, "rev-parse", "HEAD"),
            tree or git(self.repository, "rev-parse", "HEAD^{tree}"),
            ARTIFACTS if artifacts is None else artifacts,
            configuration,
        )

    def results(self, blocks=None, built=None, **header):
        runs = fx.paired(blocks or FAST, built=(None, built or self.candidate()))
        return fx.write(self.scratch, "results.json", fx.results(runs, **header))

    def tool(self, command, *arguments):
        return subprocess.run(
            [sys.executable, "-B", str(TOOL), command, "--repository", str(self.repository)]
            + [str(argument) for argument in arguments],
            capture_output=True,
            text=True,
            check=False,
            stdin=subprocess.DEVNULL,
            timeout=60,
        )

    def write_receipt(self, results=None, output=None):
        return self.tool(
            "receipt",
            "--baseline",
            self.baseline,
            "--output",
            output or self.receipt,
            results or self.results(),
        )

    def verify(self, product="andarium", *extra):
        return self.tool("verify-receipt", "--receipt", self.receipt, "--product", product, *extra)

    def assert_refused(self, run, reason):
        self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
        self.assertIn(reason, run.stdout)


class ReceiptTests(Fixture):
    def test_a_receipt_binds_the_commit_and_verifies(self):
        written = self.write_receipt()
        self.assertEqual(written.returncode, 0, written.stdout + written.stderr)
        receipt = json.loads(self.receipt.read_text())
        self.assertEqual(receipt["status"], "clear")
        self.assertEqual(receipt["commit"], git(self.repository, "rev-parse", "HEAD"))
        self.assertEqual(receipt["tree"], git(self.repository, "rev-parse", "HEAD^{tree}"))
        self.assertEqual(receipt["artifacts"], ARTIFACTS)
        self.assertEqual(receipt["baselineKey"], fx.baseline()["key"])
        self.assertEqual(
            receipt["verdicts"],
            [
                {
                    "workload": "dex2oat",
                    "metric": "dex64",
                    "engine": "gadgets",
                    "outcome": "BETTER",
                    "blocks": 4,
                    "interval": [0.8, 0.8],
                }
            ],
        )
        self.assertNotIn(str(self.scratch), self.receipt.read_text())
        cleared = self.verify("andarium", "--baseline", self.baseline)
        self.assertEqual(cleared.returncode, 0, cleared.stdout + cleared.stderr)

    def test_a_dirty_tree_is_refused(self):
        fx.write(self.repository, "untracked.txt", "x")
        self.assert_refused(self.write_receipt(), "not clean")
        self.assertFalse(self.receipt.exists())

    def test_a_stale_build_is_refused(self):
        for built, reason in (
            (self.candidate(artifacts={**ARTIFACTS, "android-release": "old"}), "android-release"),
            (self.candidate(commit_id="b" * 40), "stale build"),
            (self.candidate(tree="d" * 40), "stale build"),
            (self.candidate(configuration="Debug"), "not Release"),
        ):
            with self.subTest(reason=reason):
                self.assert_refused(self.write_receipt(self.results(built=built)), reason)
                self.assertFalse(self.receipt.exists())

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
        fx.write(
            self.repository,
            judge.DESCRIPTORS["andarium"]["android-release"][0],
            "LINEAGE24_ACCEPTED_RELEASE_ID='newer'\n",
        )
        self.assert_refused(self.verify(), "not clean")
        commit(self.repository, "a newer image")
        refused = self.verify()
        self.assert_refused(refused, "another commit")
        self.assertIn("accepted artifacts differ", refused.stdout)

    def test_the_manifest_product_and_baseline_are_bound(self):
        self.assertEqual(self.write_receipt().returncode, 0)
        other = fx.write(self.scratch, "other.json", fx.baseline(commit="e" * 40))
        self.assert_refused(self.verify("andarium", "--baseline", other), "baseline differs")
        self.assert_refused(self.verify("deckarium"), "not deckarium")

    def test_every_row_of_the_product_must_be_there(self):
        self.assertEqual(self.write_receipt().returncode, 0)
        receipt = json.loads(self.receipt.read_text())
        receipt["verdicts"] = []
        self.receipt.write_text(json.dumps(receipt))
        self.assert_refused(self.verify(), "is absent")
        receipt["extra"] = 1
        self.receipt.write_text(json.dumps(receipt))
        malformed = self.verify()
        self.assertEqual(malformed.returncode, 2, malformed.stdout + malformed.stderr)


if __name__ == "__main__":
    unittest.main()
