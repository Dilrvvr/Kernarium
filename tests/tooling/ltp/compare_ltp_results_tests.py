#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tests for the LTP campaign comparison report."""

from __future__ import annotations

import contextlib
import io
import json
import pathlib
import sys
import tempfile
import unittest

# Importing the tool must not leave a bytecode cache beside it.
sys.dont_write_bytecode = True
LTP_ROOT = pathlib.Path(__file__).resolve().parents[2] / "integration/ltp"
sys.path.insert(0, str(LTP_ROOT))
import compare_ltp_results as compare  # noqa: E402

CLEAN = {"passed": 1, "failed": 0, "broken": 0, "skipped": 0, "warnings": 0}
SKIP = {"skipped": 1}
FAIL = {"passed": 0, "failed": 1}


def record(case: str, accepted: bool, return_code: int | None, summary: dict, error=None) -> dict:
    return {
        "case": case,
        "engine": "gadgets",
        "accepted": accepted,
        "return_code": return_code,
        "summary": summary,
        "error": error,
    }


def write_campaign(directory: pathlib.Path, records: list[dict]) -> pathlib.Path:
    directory.mkdir()
    (directory / "summary.json").write_text(
        json.dumps({"schema_version": 1, "cases": records}), encoding="utf-8"
    )
    return directory


class OutcomeTests(unittest.TestCase):
    def test_outcome_classes_ignore_the_expectation(self) -> None:
        self.assertEqual(compare.outcome(record("a/b", True, 0, CLEAN)), "pass")
        self.assertEqual(compare.outcome(record("a/b", True, 32, SKIP)), "skip")
        self.assertEqual(compare.outcome(record("a/b", False, 1, FAIL)), "fail")
        self.assertEqual(compare.outcome(record("a/b", False, 2, {"broken": 1})), "fail")
        self.assertEqual(
            compare.outcome(record("a/b", True, 0, {"passed": 2, "skipped": 1})),
            "pass-with-skip",
        )
        self.assertEqual(compare.outcome(record("a/b", True, 127, {})), "no-result")
        self.assertEqual(
            compare.outcome(record("a/b", False, 1, {"passed": 1})), "pass-nonzero-exit"
        )

    def test_a_harness_error_or_missing_exit_status_is_an_error(self) -> None:
        self.assertEqual(compare.outcome(record("a/b", False, None, {}, "timed out")), "error")
        self.assertEqual(compare.outcome(record("a/b", False, None, CLEAN)), "error")


class CompareTests(unittest.TestCase):
    def report(self, old: list[dict], new: list[dict]) -> str:
        with tempfile.TemporaryDirectory() as scratch:
            root = pathlib.Path(scratch)
            old_dir = write_campaign(root / "old", old)
            new_dir = write_campaign(root / "new", new)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                compare.compare(compare.load_summary(old_dir), compare.load_summary(new_dir))
            return output.getvalue()

    def test_every_difference_has_its_own_section(self) -> None:
        text = self.report(
            [
                record("s/stable", True, 0, CLEAN),
                record("s/regressed", True, 0, CLEAN),
                record("s/recovered", False, 1, FAIL),
                record("s/still-bad", False, 1, FAIL),
                record("s/skips-now", True, 0, CLEAN),
                record("s/gone", True, 0, CLEAN),
            ],
            [
                record("s/stable", True, 0, CLEAN),
                record("s/regressed", False, 1, FAIL),
                record("s/recovered", True, 0, CLEAN),
                record("s/still-bad", False, 2, {"broken": 1}),
                record("s/skips-now", True, 32, SKIP),
                record("s/added", True, 0, CLEAN),
            ],
        )
        sections = {}
        current = None
        for line in text.splitlines():
            if line.startswith("== "):
                current = line.split(":", 1)[0][3:] + ":" + line.rsplit(":", 1)[1]
                sections[current] = []
            elif current is not None and line.startswith("  "):
                sections[current].append(line.strip())
        by_title = {title.rsplit(":", 1)[0]: lines for title, lines in sections.items()}
        self.assertEqual(
            [
                line.split(":")[0]
                for line in by_title["accepted before, rejected now (triage these)"]
            ],
            ["s/regressed"],
        )
        self.assertEqual(
            [line.split(":")[0] for line in by_title["rejected before, accepted now"]],
            ["s/recovered"],
        )
        self.assertEqual(
            [line.split(":")[0] for line in by_title["rejected in both"]], ["s/still-bad"]
        )
        self.assertEqual(
            [line.split(":")[0] for line in by_title["accepted in both, observed outcome changed"]],
            ["s/skips-now"],
        )
        self.assertEqual(by_title["only in the old campaign"], ["s/gone"])
        self.assertEqual(by_title["only in the new campaign"], ["s/added"])
        self.assertIn("old: 6 cases, 4 accepted, 2 rejected", text)

    def test_identical_campaigns_report_no_difference(self) -> None:
        cases = [record("s/a", True, 0, CLEAN), record("s/b", True, 32, SKIP)]
        text = self.report(cases, cases)
        for title in ("rejected now", "accepted now", "rejected in both", "changed", "only in"):
            self.assertRegex(text, rf"== [^\n]*{title}[^\n]*: 0\n")


class LoadTests(unittest.TestCase):
    def test_a_duplicate_case_or_unknown_schema_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = pathlib.Path(scratch)
            duplicate = write_campaign(
                root / "dup", [record("s/a", True, 0, CLEAN), record("s/a", True, 0, CLEAN)]
            )
            with self.assertRaisesRegex(ValueError, "duplicate case s/a"):
                compare.load_summary(duplicate)
            future = root / "future"
            future.mkdir()
            (future / "summary.json").write_text('{"schema_version": 2, "cases": []}')
            with self.assertRaisesRegex(ValueError, "schema_version"):
                compare.load_summary(future)

    def test_a_missing_summary_ends_the_command_with_status_two(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            argv = sys.argv
            sys.argv = ["compare_ltp_results.py", scratch, scratch]
            try:
                with contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(compare.main(), 2)
            finally:
                sys.argv = argv


if __name__ == "__main__":
    unittest.main()
