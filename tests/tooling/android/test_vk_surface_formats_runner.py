#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The surface-format runner's reading of what the image's check prints.

run_android_vk_surface_formats.py runs kernarium_vk_surface_formats in an
Android guest and requires every check of it. The fixtures in
vk_surface_formats_output/ are the tool's own output as guests printed it, each
with the exit marker the runner's shell wrapper appends:

- accepted-image.txt: a release whose loader calls a missing entry point, so
  every Vulkan 1.0 case dies;
- guarded-loader.txt: the same release with a loader that neither asks the
  driver about the format in question nor gives a 1.0 instance a query it has no
  entry for (the lines of api10-queries are written from the tool's source);
- no-24-bit-buffer.txt: a release whose allocator offers no 24-bit buffer, so
  that the loader never asks and the cases prove nothing.

The reading of the lines themselves is run_android_rgb888_buffers.py's, held by
test_rgb888_runner.py.
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import subprocess
import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
SCRIPT = HERE.parents[1] / "integration/android/run_android_vk_surface_formats.py"
FIXTURES = HERE / "vk_surface_formats_output"
sys.path.insert(0, str(SCRIPT.parent))
SPEC = importlib.util.spec_from_file_location("run_android_vk_surface_formats", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)
lines = runner.tool_lines

# The cases that die in a loader that calls a missing entry point: every one with
# a Vulkan 1.0 instance, which is every case but the 1.1 control.
OLD_CASES = runner.CASES[:-1]


def fixture(name: str) -> str:
    return (FIXTURES / name).read_text()


def problems(text: str) -> list[str]:
    return lines.evaluate(lines.parse(text), runner.required_checks())


class Guest:
    """What `check` needs of a device: the fingerprint and the tool's run."""

    serial = "127.0.0.1:1"

    def __init__(self, output: str) -> None:
        self.output = output
        self.commands: list[str] = []

    def shell(self, command: str) -> str:
        return "a fingerprint"

    def run(self, *arguments: str, timeout: int = 30) -> subprocess.CompletedProcess:
        self.commands.append(arguments[-1])
        return subprocess.CompletedProcess([], 0, self.output, "")


class FixtureTests(unittest.TestCase):
    def test_a_loader_that_asks_no_missing_entry_point_is_a_proof(self) -> None:
        report = lines.parse(fixture("guarded-loader.txt"))
        self.assertEqual(lines.evaluate(report, runner.required_checks()), [])
        self.assertEqual(report.final, ("PASS", len(runner.required_checks()), 0))
        self.assertEqual([check.name for check in report.checks], runner.required_checks())

    def test_the_accepted_release_fails_in_every_1_0_case(self) -> None:
        report = lines.parse(fixture("accepted-image.txt"))
        verdicts = {check.name: (check.verdict, check.why) for check in report.checks}
        for name in OLD_CASES:
            self.assertEqual(verdicts[name], ("FAIL", "the process died on signal 11"), name)
        self.assertEqual(verdicts["api11"], ("PASS", ""))
        self.assertEqual(verdicts["buffer-offered"], ("PASS", ""))
        self.assertEqual(verdicts["same-formats"], ("FAIL", "a 1.0 case gave no list"))
        self.assertIn("the last line says FAIL", problems(fixture("accepted-image.txt")))

    def test_an_allocator_that_offers_no_24_bit_buffer_is_not_a_proof(self) -> None:
        found = problems(fixture("no-24-bit-buffer.txt"))
        self.assertEqual(
            [problem.split(" ", 1)[0] for problem in found],
            ["the", "api10-queries", "buffer-offered"],
            found,
        )

    def test_every_check_is_required(self) -> None:
        text = fixture("guarded-loader.txt")
        total = len(runner.required_checks())
        for name in runner.required_checks():
            with self.subTest(check=name):
                missing = text.replace(f"PASS {name}\n", "", 1).replace(
                    f"PASS: {total} checks", f"PASS: {total - 1} checks"
                )
                self.assertIn(f"the check {name} has no line", problems(missing))


class CheckTests(unittest.TestCase):
    def run_check(self, guest: Guest) -> None:
        with contextlib.redirect_stdout(io.StringIO()):
            runner.check(guest)

    def test_the_check_runs_this_tool(self) -> None:
        guest = Guest(fixture("guarded-loader.txt"))
        self.run_check(guest)
        self.assertEqual(guest.commands, [f"{runner.TOOL}; echo {lines.EXIT_MARKER}$?"])

    def test_the_check_fails_on_the_accepted_release(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "api10 FAIL: the process died on signal 11"):
            self.run_check(Guest(fixture("accepted-image.txt")))

    def test_one_case_that_dies_fails_the_check(self) -> None:
        total = len(runner.required_checks())
        for name in runner.CASES:
            with self.subTest(check=name):
                died = (
                    fixture("guarded-loader.txt")
                    .replace(f"PASS {name}\n", f"FAIL {name}: the process died on signal 11\n", 1)
                    .replace(
                        f"PASS: {total} checks, 0 failed", f"FAIL: {total} checks, 1 failed", 1
                    )
                    .replace("kernarium-exit=0", "kernarium-exit=1")
                )
                with self.assertRaisesRegex(
                    runner.Failure, f"{name} FAIL: the process died on signal 11"
                ):
                    self.run_check(Guest(died))


if __name__ == "__main__":
    unittest.main()
