#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The wrapper of a row that expects a refusal passes only for the expected
status and diagnostic together."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import pathlib
import subprocess
import sys
import unittest


WRAPPER = pathlib.Path(__file__).resolve().with_name("expect_refusal.py")
DIAGNOSTIC = "the input's own fault"


def wrapped(status: int, line: str, stream: str = "stderr") -> int:
    """The wrapper's status for a command that writes `line` and exits with
    `status`, expected to refuse with status 1."""
    command = f"import sys; print({line!r}, file=sys.{stream}); raise SystemExit({status})"
    return subprocess.run(
        [
            sys.executable,
            "-B",
            str(WRAPPER),
            "--status",
            "1",
            "--diagnostic",
            DIAGNOSTIC,
            "--",
            sys.executable,
            "-B",
            "-c",
            command,
        ],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        timeout=30,
    ).returncode


class ExpectRefusalTests(unittest.TestCase):
    def test_the_status_and_the_diagnostic_together_pass(self) -> None:
        for stream in ("stdout", "stderr"):
            with self.subTest(stream=stream):
                self.assertEqual(wrapped(1, f"x: {DIAGNOSTIC}", stream), 0)

    def test_the_diagnostic_of_a_command_that_succeeds_fails(self) -> None:
        self.assertEqual(wrapped(0, DIAGNOSTIC), 1)

    def test_another_status_fails(self) -> None:
        self.assertEqual(wrapped(2, DIAGNOSTIC), 1)

    def test_a_refusal_without_the_diagnostic_fails(self) -> None:
        self.assertEqual(wrapped(1, "does not exist"), 1)


if __name__ == "__main__":
    unittest.main()
