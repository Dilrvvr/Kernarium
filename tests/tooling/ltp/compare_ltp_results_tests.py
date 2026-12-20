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
import run_guest_ltp as runner  # noqa: E402

CLEAN = {"passed": 1, "failed": 0, "broken": 0, "skipped": 0, "warnings": 0}
SKIP = {"skipped": 1}
FAIL = {"passed": 0, "failed": 1}


def record(
    case: str, accepted: bool, return_code: int | None, summary: dict, error=None, engine="gadgets"
) -> dict:
    return {
        "case": case,
        "engine": engine,
        "accepted": accepted,
        "return_code": return_code,
        "summary": summary,
        "error": error,
    }


def summary_of(records: list[dict], **fields: object) -> dict:
    data = {
        "schema_version": 2,
        "architecture": "arm64",
        "engine": "gadgets",
        "complete": True,
        "expected_cases": [item["case"] for item in records],
        "completed": len(records),
        "failures": sum(not item["accepted"] for item in records),
        "cases": records,
    }
    data.update(fields)
    return data


def write_campaign(directory: pathlib.Path, records: list[dict], **fields: object) -> pathlib.Path:
    directory.mkdir()
    (directory / "summary.json").write_text(
        json.dumps(summary_of(records, **fields)), encoding="utf-8"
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

    def test_a_description_names_every_count_and_the_error(self) -> None:
        text = compare.describe(
            record("a/b", False, None, {"passed": 2, "warnings": 1}, "timed out")
        )
        self.assertEqual(text, "rc=None error pass=2 fail=0 broken=0 skip=0 warn=1 error=timed out")


class CompareTests(unittest.TestCase):
    def report(self, old: list[dict], new: list[dict]) -> tuple[str, dict]:
        with tempfile.TemporaryDirectory() as scratch:
            root = pathlib.Path(scratch)
            old_dir = write_campaign(root / "old", old)
            new_dir = write_campaign(root / "new", new)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                findings = compare.compare(
                    compare.load_summary(old_dir), compare.load_summary(new_dir)
                )
            return output.getvalue(), findings

    def sections(self, text: str) -> dict[str, list[str]]:
        sections: dict[str, list[str]] = {}
        current = None
        for line in text.splitlines():
            if line.startswith("== "):
                current = line[3:].rsplit(":", 1)[0]
                sections[current] = []
            elif current is not None and line.startswith("  "):
                sections[current].append(line.strip())
        return sections

    def test_every_difference_has_its_own_section(self) -> None:
        text, findings = self.report(
            [
                record("s/stable", True, 0, CLEAN),
                record("s/regressed", True, 0, CLEAN),
                record("s/recovered", False, 1, FAIL),
                record("s/still-bad", False, 1, FAIL),
                record("s/skips-now", True, 0, CLEAN),
                record("s/into-skip", True, 0, CLEAN),
                record("s/fewer", True, 0, {"passed": 23}),
                record("s/gone", True, 0, CLEAN),
            ],
            [
                record("s/stable", True, 0, CLEAN),
                record("s/regressed", False, 1, FAIL),
                record("s/recovered", True, 0, CLEAN),
                record("s/still-bad", False, 2, {"broken": 1}),
                record("s/skips-now", True, 32, SKIP),
                record("s/into-skip", True, 0, {"passed": 1, "skipped": 1}),
                record("s/fewer", True, 0, {"passed": 1}),
                record("s/added", True, 0, CLEAN),
            ],
        )
        by_title = self.sections(text)
        names = {title: [line.split(":")[0] for line in lines] for title, lines in by_title.items()}
        self.assertEqual(names["accepted before, rejected now (triage these)"], ["s/regressed"])
        self.assertEqual(names["rejected before, accepted now"], ["s/recovered"])
        self.assertEqual(names["rejected in both"], ["s/still-bad"])
        self.assertEqual(
            names["accepted in both, observed outcome changed"], ["s/into-skip", "s/skips-now"]
        )
        self.assertEqual(names["accepted in both, same outcome, counts changed"], ["s/fewer"])
        self.assertEqual(names["only in the old campaign"], ["s/gone"])
        self.assertEqual(names["only in the new campaign"], ["s/added"])
        self.assertIn("old: arm64 gadgets: 8 cases, 6 accepted, 2 rejected", text)
        self.assertEqual(sorted(findings["worse"]), ["s/fewer", "s/into-skip", "s/skips-now"])

    def test_identical_campaigns_report_no_difference(self) -> None:
        cases = [record("s/a", True, 0, CLEAN), record("s/b", True, 32, SKIP)]
        text, findings = self.report(cases, cases)
        for title in ("rejected now", "accepted now", "rejected in both", "changed", "only in"):
            self.assertRegex(text, rf"== [^\n]*{title}[^\n]*: 0\n")
        self.assertEqual(findings, {"regressions": [], "coverage": [], "worse": []})

    def test_count_changes_the_manifest_accepts_are_not_hidden(self) -> None:
        # Pairs the manifest's own acceptance lets through, which a class-only
        # comparison reported as no change.
        cases = [
            ("s/accept03", {"passed": 23}, {"passed": 1}),
            ("s/accept4_01", {"passed": 8, "skipped": 1}, {"passed": 1, "skipped": 8}),
            ("s/memcg", {"passed": 1, "broken": 1}, {"passed": 1, "failed": 1}),
            ("s/warns", {"passed": 2}, {"passed": 2, "warnings": 1}),
        ]
        text, findings = self.report(
            [record(key, True, 0, before) for key, before, _ in cases],
            [record(key, True, 0, after) for key, _, after in cases],
        )
        lines = self.sections(text)["accepted in both, same outcome, counts changed"]
        self.assertEqual(len(lines), 4)
        self.assertEqual(
            sorted(findings["worse"]),
            ["s/accept03", "s/accept4_01", "s/memcg", "s/warns"],
        )
        self.assertIn("old rc=0 pass-with-skip pass=8 fail=0 broken=0 skip=1", text)
        self.assertIn("new rc=0 pass-with-skip pass=1 fail=0 broken=0 skip=8", text)
        # A broken that became a failed is a same-class change in its own right.
        self.assertIn(
            "s/memcg: old rc=0 fail pass=1 fail=0 broken=1 skip=0 warn=0 | "
            "new rc=0 fail pass=1 fail=1 broken=0 skip=0 warn=0",
            text,
        )

    def test_improving_count_changes_are_shown_and_do_not_count_as_worse(self) -> None:
        text, findings = self.report(
            [record("s/a", True, 0, {"passed": 2, "skipped": 3})],
            [record("s/a", True, 0, {"passed": 5, "skipped": 1})],
        )
        self.assertEqual(
            len(self.sections(text)["accepted in both, same outcome, counts changed"]), 1
        )
        self.assertEqual(findings["worse"], [])

    def test_a_pass_that_turns_into_a_failure_is_named_with_its_acceptance(self) -> None:
        text, findings = self.report(
            [record("s/a", True, 0, CLEAN)],
            [
                record("s/a", True, 0, CLEAN),
                record("s/new-fail", False, 1, FAIL),
                record("s/new-pass", True, 0, CLEAN),
            ],
        )
        added = self.sections(text)["only in the new campaign"]
        self.assertEqual(
            added,
            [
                "s/new-fail: accepted=False rc=1 fail pass=0 fail=1 broken=0 skip=0 warn=0",
                "s/new-pass: accepted=True rc=0 pass pass=1 fail=0 broken=0 skip=0 warn=0",
            ],
        )
        self.assertEqual(len(findings["coverage"]), 2)
        text, findings = self.report(
            [record("s/a", True, 0, CLEAN)], [record("s/a", False, None, {}, "timed out")]
        )
        self.assertEqual(len(findings["regressions"]), 1)
        self.assertIn("error=timed out", text)


class LoadTests(unittest.TestCase):
    def load(self, records: list[dict], **fields: object) -> dict:
        with tempfile.TemporaryDirectory() as scratch:
            return compare.load_summary(
                write_campaign(pathlib.Path(scratch) / "run", records, **fields)
            )

    def test_a_valid_campaign_is_read(self) -> None:
        data = self.load([record("s/a", True, 0, CLEAN)])
        self.assertEqual(list(data["cases"]), ["s/a"])

    def test_every_way_a_campaign_can_be_stale_partial_or_wrong_is_refused(self) -> None:
        good = [record("s/a", True, 0, CLEAN), record("s/b", True, 0, CLEAN)]
        for label, records, fields, message in (
            (
                "duplicate",
                good + [good[0]],
                {"expected_cases": ["s/a", "s/b"], "completed": 3},
                "duplicate case s/a",
            ),
            ("an old format", good, {"schema_version": 1}, "schema_version"),
            ("a future format", good, {"schema_version": 3}, "schema_version"),
            ("not complete", good, {"complete": False}, "did not complete"),
            ("no completion marker", good, {"complete": None}, "did not complete"),
            ("no cases", [], {}, "no expected cases"),
            ("a missing case", good[:1], {"expected_cases": ["s/a", "s/b"]}, "missing 1: s/b"),
            ("an unexpected case", good, {"expected_cases": ["s/a"]}, "unexpected 1"),
            (
                "a repeated expected case",
                good,
                {"expected_cases": ["s/a", "s/a"]},
                "no expected cases",
            ),
            ("no architecture", good, {"architecture": ""}, "no architecture"),
            ("no engine", good, {"engine": None}, "no engine"),
            (
                "a case of another engine",
                [good[0], record("s/b", True, 0, CLEAN, engine="jit")],
                {},
                "another engine",
            ),
            ("a wrong completed count", good, {"completed": 17}, "completed 17"),
            ("a wrong failure count", good, {"failures": 1}, "failure count"),
        ):
            with self.subTest(label), self.assertRaisesRegex(ValueError, message):
                self.load(records, **fields)

    def test_campaigns_of_another_architecture_or_engine_are_not_compared(self) -> None:
        arm = self.load([record("s/a", True, 0, CLEAN)])
        x86 = self.load([record("s/a", True, 0, CLEAN)], architecture="x86_64")
        jit = self.load([record("s/a", True, 0, CLEAN, engine="jit")], engine="jit")
        with self.assertRaisesRegex(ValueError, "different architectures: arm64 and x86_64"):
            compare.check_compatible(arm, x86)
        with self.assertRaisesRegex(ValueError, "different engines: gadgets and jit"):
            compare.check_compatible(arm, jit)
        compare.check_compatible(arm, jit, across_engines=True)
        with self.assertRaisesRegex(ValueError, "different architectures"):
            compare.check_compatible(arm, x86, across_engines=True)


class CommandTests(unittest.TestCase):
    def command(self, old: list[dict], new: list[dict], *options: str, **new_fields: object):
        with tempfile.TemporaryDirectory() as scratch:
            root = pathlib.Path(scratch)
            old_dir = write_campaign(root / "old", old)
            new_dir = write_campaign(root / "new", new, **new_fields)
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                status = compare.main([str(old_dir), str(new_dir), *options])
            return status, out.getvalue(), err.getvalue()

    def test_the_report_alone_exits_zero_and_strict_exits_one_on_a_regression(self) -> None:
        good = [record("s/a", True, 0, CLEAN)]
        bad = [record("s/a", False, 1, FAIL)]
        self.assertEqual(self.command(good, bad)[0], 0)
        status, _, error = self.command(good, bad, "--strict")
        self.assertEqual(status, 1)
        self.assertIn("regressions 1", error)

    def test_strict_exits_one_on_coverage_or_worse_counts_and_zero_when_nothing_moved(self) -> None:
        good = [record("s/a", True, 0, CLEAN)]
        self.assertEqual(self.command(good, good, "--strict")[0], 0)
        self.assertEqual(
            self.command(good, good + [record("s/b", True, 0, CLEAN)], "--strict")[0], 1
        )
        self.assertEqual(
            self.command(good + [record("s/b", True, 0, CLEAN)], good, "--strict")[0], 1
        )
        fewer = [record("s/a", True, 0, {"passed": 2})]
        self.assertEqual(self.command(fewer, good, "--strict")[0], 1)
        self.assertEqual(self.command(good, fewer, "--strict")[0], 0)

    def test_invalid_input_exits_two_even_under_strict(self) -> None:
        good = [record("s/a", True, 0, CLEAN)]
        for options, fields in (
            (("--strict",), {"complete": False}),
            ((), {"expected_cases": ["s/a", "s/b"]}),
            (("--strict",), {"architecture": "x86_64"}),
            ((), {"architecture": "x86_64"}),
        ):
            with self.subTest(fields=fields):
                self.assertEqual(self.command(good, good, *options, **fields)[0], 2)
        jit = [record("s/a", True, 0, CLEAN, engine="jit")]
        self.assertEqual(self.command(good, jit, "--across-engines", engine="jit")[0], 0)
        self.assertEqual(self.command(good, jit, engine="jit")[0], 2)

    def test_a_missing_or_malformed_summary_ends_the_command_with_status_two(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(compare.main([scratch, scratch]), 2)
            (pathlib.Path(scratch) / "summary.json").write_text('{"schema_version":2,"cases":[')
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(compare.main([scratch, scratch]), 2)


class RunnerSummaryTests(unittest.TestCase):
    """What run_guest_ltp.py writes is what the comparison accepts, and nothing stale survives."""

    def run_main(self, results: pathlib.Path, keys: list[str], worker, *extra: str) -> int:
        manifest = pathlib.Path(results).parent / "manifest.tsv"
        manifest.write_text(
            "syscalls\tabort01\tabort01\tpass\t60\tr\n"
            "syscalls\taccept01\taccept01\tpass\t60\tr\n"
            "syscalls\tbind06\tbind06\tpass\t60\tr\thost-pressure\n",
            encoding="utf-8",
        )
        argv = [
            "run_guest_ltp.py",
            "--emulator",
            str(manifest),
            "--rootfs",
            str(manifest),
            "--manifest",
            str(manifest),
            "--modules-builtin",
            str(manifest),
            "--results-dir",
            str(results),
            "--engine",
            "gadgets",
            "--quiet",
            *extra,
        ]
        for key in keys:
            argv += ["--case", key]
        from unittest import mock

        patches = (
            mock.patch.object(runner, "cleanup_stale_swap_images"),
            mock.patch.object(runner, "load_modules_builtin", return_value=(b"", "")),
            mock.patch.object(runner, "ltp_builtin_driver_payloads", return_value={}),
            mock.patch.object(runner, "run_case", worker),
            mock.patch.object(sys, "argv", argv),
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()),
        )
        with contextlib.ExitStack() as stack:
            for item in patches:
                stack.enter_context(item)
            return runner.main()

    @staticmethod
    def passing(*arguments, **keywords):
        return runner.Result(arguments[3], 0, {"passed": 1}, "ok")

    @staticmethod
    def failing(*arguments, **keywords):
        return runner.Result(arguments[3], 1, {"failed": 1}, "FAIL")

    def test_a_finished_campaign_records_what_the_comparison_checks(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            results = pathlib.Path(scratch) / "results"
            status = self.run_main(results, ["syscalls/abort01", "syscalls/accept01"], self.passing)
            self.assertEqual(status, 0)
            data = compare.load_summary(results)
        self.assertEqual(data["architecture"], "arm64")
        self.assertEqual(data["engine"], "gadgets")
        self.assertEqual(data["expected_cases"], ["syscalls/abort01", "syscalls/accept01"])
        self.assertTrue(data["complete"])

    def test_an_interrupted_rerun_leaves_no_earlier_completion_behind(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            results = pathlib.Path(scratch) / "results"
            keys = ["syscalls/abort01", "syscalls/accept01"]
            self.assertEqual(self.run_main(results, keys, self.passing), 0)

            def interrupted(*arguments, **keywords):
                if arguments[3].key == "syscalls/accept01":
                    raise KeyboardInterrupt
                return self.failing(*arguments)

            with self.assertRaises(KeyboardInterrupt):
                self.run_main(results, keys, interrupted)
            self.assertFalse((results / "summary.json").exists())
            with self.assertRaises(FileNotFoundError):
                compare.load_summary(results)

    def test_a_campaign_stopped_by_fail_fast_is_marked_incomplete(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            results = pathlib.Path(scratch) / "results"
            keys = ["syscalls/abort01", "syscalls/accept01"]
            status = self.run_main(results, keys, self.failing, "--fail-fast")
            self.assertEqual(status, 1)
            summary = json.loads((results / "summary.json").read_text(encoding="utf-8"))
            self.assertFalse(summary["complete"])
            with self.assertRaisesRegex(ValueError, "did not complete"):
                compare.load_summary(results)

    def test_a_selection_with_no_cases_is_an_error_not_a_success(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            results = pathlib.Path(scratch) / "results"
            # The only case is a host-pressure one, which is off by default.
            status = self.run_main(results, ["syscalls/bind06"], self.passing)
            self.assertEqual(status, 2)
            self.assertFalse((results / "summary.json").exists())


if __name__ == "__main__":
    unittest.main()
