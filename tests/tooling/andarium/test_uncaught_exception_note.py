#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A guest's start puts the uncaught-exception handler in front of its record.

The system's crash report of an uncaught exception says only "abort() called".
`UncaughtExceptionNote` adds the exception's name and reason to the start
record (`start.txt`, `StartRecord`) from the handler it installs, and the
handler names the record it was given: the one `LiveRuntime` has just written
for the start. A start that writes the record and does not install the handler
leaves the next crash as unexplained as before, and a handler that names another
path adds to a record that is not there. The recording itself is the
AndariumCore tests' (`UncaughtExceptionRecordTests`); this reads
`LiveRuntime`'s source for the one place that connects them.
"""

from __future__ import annotations

import argparse
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]

LIVE_RUNTIME = "Andarium/Andarium/Live/LiveRuntime.swift"

# Comments are not code, and a string literal's text is not either.
COMMENT_OR_STRING = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"', re.DOTALL)

# `StartRecord(` with its arguments (parentheses nest three deep at most) and
# the `.write(to: <name>)` that follows.
ARGUMENTS = r"\((?:[^()]|\((?:[^()]|\([^()]*\))*\))*\)"
WRITE = re.compile(rf"\bStartRecord\s*{ARGUMENTS}\s*\.write\s*\(\s*to\s*:\s*(\w+)\s*\)", re.DOTALL)
INSTALL = re.compile(r"\bUncaughtExceptionNote\s*\.install\s*\(\s*startRecord\s*:\s*(\w+)\s*\)")


def code(text: str) -> str:
    return COMMENT_OR_STRING.sub(lambda match: "" if match.group(0)[0] == "/" else '""', text)


def problem(source: str) -> str | None:
    """Why `source` does not install the handler for the record it writes, or None."""
    text = code(source)
    writes = list(WRITE.finditer(text))
    if len(writes) != 1:
        return f"expected one StartRecord(...).write(to:) in the start, found {len(writes)}"
    installs = list(INSTALL.finditer(text))
    if not installs:
        return "the start does not call UncaughtExceptionNote.install(startRecord:)"
    if len(installs) != 1:
        return "the start installs the handler more than once"
    write, install = writes[0], installs[0]
    if install.start() < write.end():
        return "the handler is installed before the record is written"
    if install.group(1) != write.group(1):
        return f"the handler names {install.group(1)}, not the record written ({write.group(1)})"
    between = text[write.end() : install.start()]
    if between.count("{") != between.count("}") or "return" in between:
        return "the install is not reached whenever the record is written"
    return None


class LiveRuntimeStart(unittest.TestCase):
    root = ROOT

    def test_the_start_installs_the_handler_for_the_record_it_writes(self) -> None:
        source = (self.root / LIVE_RUNTIME).read_text(encoding="utf-8")
        self.assertIsNone(problem(source), LIVE_RUNTIME)


class Fixtures(unittest.TestCase):
    """The check refuses a start that does not connect the two."""

    def start(self, statements: str) -> str:
        return (
            "final class LiveRuntime {\n    func start() {\n"
            "        if let sessionRecord {\n"
            "            let startRecord = sessionRecord.deletingLastPathComponent()\n"
            "                .appendingPathComponent(BugReportAttachments.startRecord)\n"
            f"{statements}\n        }}\n    }}\n}}\n"
        )

    WRITE_LINES = (
        "            StartRecord(\n"
        "                translatedLibraries: extras.translatedLibraries.word, engine: extras.engine.record,\n"
        "                processID: Int(getpid()), at: Date(), hosted: HostedRun.current)\n"
        "                .write(to: startRecord)\n"
    )
    INSTALL_LINE = "            UncaughtExceptionNote.install(startRecord: startRecord)\n"

    def test_the_install_after_the_write_passes(self) -> None:
        self.assertIsNone(problem(self.start(self.WRITE_LINES + self.INSTALL_LINE)))

    def test_no_install_is_refused(self) -> None:
        self.assertIn("does not call", problem(self.start(self.WRITE_LINES)) or "")

    def test_an_install_only_in_a_comment_or_a_string_is_refused(self) -> None:
        for text in (
            "            // UncaughtExceptionNote.install(startRecord: startRecord)\n",
            '            print("UncaughtExceptionNote.install(startRecord: startRecord)")\n',
        ):
            with self.subTest(text=text):
                self.assertIn("does not call", problem(self.start(self.WRITE_LINES + text)) or "")

    def test_an_install_before_the_write_is_refused(self) -> None:
        self.assertIn(
            "before the record", problem(self.start(self.INSTALL_LINE + self.WRITE_LINES)) or ""
        )

    def test_an_install_for_another_path_is_refused(self) -> None:
        other = self.INSTALL_LINE.replace("startRecord)", "sessionRecord)")
        self.assertIn("names sessionRecord", problem(self.start(self.WRITE_LINES + other)) or "")

    def test_a_second_install_is_refused(self) -> None:
        self.assertIn(
            "more than once", problem(self.start(self.WRITE_LINES + self.INSTALL_LINE * 2)) or ""
        )

    def test_an_install_a_branch_may_skip_is_refused(self) -> None:
        guarded = "            if Bool.random() {\n    " + self.INSTALL_LINE + "            }\n"
        self.assertIn("not reached", problem(self.start(self.WRITE_LINES + guarded)) or "")

    def test_a_start_that_writes_no_record_is_refused(self) -> None:
        self.assertIn("found 0", problem(self.start(self.INSTALL_LINE)) or "")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=ROOT)
    arguments, rest = parser.parse_known_args()
    LiveRuntimeStart.root = arguments.root.resolve()
    unittest.main(argv=[sys.argv[0], *rest])
